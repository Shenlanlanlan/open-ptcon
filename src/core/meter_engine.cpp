#include "core/meter_engine.hpp"

#include <cmath>
#include <set>

namespace opendof::core {

MeterEngine::MeterEngine(SlotAllocator& allocator, MetricsCollector& metrics)
    : allocator_(allocator), metrics_(metrics) {}

bool MeterEngine::bind_fixed_udp_port(uint64_t conn_epoch, uint16_t udp_port) {
    std::lock_guard<std::mutex> lk(mu_);
    if (udp_port == 0) return false;
    if (ep_state_ == UdpEndpointState::BoundFixed && conn_epoch_ == conn_epoch) {
        // Already bound for this epoch — reject silent hot-swap!
        return udp_port_ == udp_port;
    }
    conn_epoch_ = conn_epoch;
    udp_port_ = udp_port;
    ep_state_ = UdpEndpointState::BoundFixed;
    return true;
}

void MeterEngine::reset_for_new_epoch(uint64_t conn_epoch) {
    std::lock_guard<std::mutex> lk(mu_);
    conn_epoch_ = conn_epoch;
    ep_state_ = UdpEndpointState::Unbound;
    udp_port_ = 0;
    pending_new_port_ = 0;
    global_map_gen_ = 0;
    by_key_.clear();
    by_meter_handle_.clear();
    by_bucket_slot_.clear();
    slot_last_wire_order_.clear();
}

bool MeterEngine::begin_endpoint_migration(uint16_t target_new_port) {
    std::lock_guard<std::mutex> lk(mu_);
    if (ep_state_ != UdpEndpointState::BoundFixed || target_new_port == 0) return false;
    pending_new_port_ = target_new_port;
    ep_state_ = UdpEndpointState::MigrateUnsub0087;
    return true;
}

bool MeterEngine::on_migration_map_removed() {
    std::lock_guard<std::mutex> lk(mu_);
    if (ep_state_ != UdpEndpointState::MigrateUnsub0087 && ep_state_ != UdpEndpointState::MigrateWaitMapRemoved) {
        return false;
    }
    ep_state_ = UdpEndpointState::MigrateSetNewAddr0013;
    return true;
}

bool MeterEngine::on_migration_addr_updated() {
    std::lock_guard<std::mutex> lk(mu_);
    if (ep_state_ != UdpEndpointState::MigrateSetNewAddr0013) return false;
    udp_port_ = pending_new_port_;
    pending_new_port_ = 0;
    ep_state_ = UdpEndpointState::MigrateResub0087;
    return true;
}

bool MeterEngine::on_migration_resubscribed() {
    std::lock_guard<std::mutex> lk(mu_);
    if (ep_state_ != UdpEndpointState::MigrateResub0087) return false;
    ep_state_ = UdpEndpointState::MigrateWaitNewMap;
    return true;
}

bool MeterEngine::on_migration_new_map_confirmed() {
    std::lock_guard<std::mutex> lk(mu_);
    if (ep_state_ != UdpEndpointState::MigrateWaitNewMap) return false;
    ep_state_ = UdpEndpointState::BoundFixed;
    return true;
}

bool MeterEngine::ensure_assignment(
    const MeterKey& key,
    const std::function<wire::AssignResult0014(uint32_t loc_proc, uint32_t loc_slot)>& wire_assign_fn,
    MeterAssignmentRecord& out_rec,
    bool& newly_assigned_out) {
    newly_assigned_out = false;
    uint32_t alloc_proc = 0;
    uint32_t alloc_slot = 0;

    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = by_key_.find(key);
        if (it != by_key_.end()) {
            out_rec = it->second;
            return true;  // Reused permanent assignment -> ZERO new slot allocations!
        }
        auto p = allocator_.allocate(2, SlotPoolKind::PersistentMeter);
        auto s = allocator_.allocate(2, SlotPoolKind::PersistentMeter);
        if (!p || !s) {
            if (p) allocator_.release(*p, 2, SlotPoolKind::PersistentMeter, true);
            if (s) allocator_.release(*s, 2, SlotPoolKind::PersistentMeter, true);
            metrics_.increment_counter("meter_slot_pool_exhausted");
            return false;
        }
        alloc_proc = *p;
        alloc_slot = *s;
    }

    // Call wire RPC outside meter mutex so we never hold locks over network I/O!
    wire::AssignResult0014 rep = wire_assign_fn ? wire_assign_fn(alloc_proc, alloc_slot) : wire::AssignResult0014{};
    if (!rep.ok || rep.meter_id == 0 || static_cast<uint32_t>(rep.function_id) != key.meter_func) {
        // Short/abnormal/mismatched reply: quarantine slots safely so wrap-around cannot collide, and fail cleanly.
        allocator_.release(alloc_proc, 2, SlotPoolKind::PersistentMeter, false);
        allocator_.release(alloc_slot, 2, SlotPoolKind::PersistentMeter, false);
        metrics_.increment_counter("meter_assign_failed");
        return false;
    }

    std::lock_guard<std::mutex> lk(mu_);
    // Re-check in case another caller raced; if so, keep existing.
    auto it = by_key_.find(key);
    if (it != by_key_.end()) {
        allocator_.release(alloc_proc, 2, SlotPoolKind::PersistentMeter, false);
        allocator_.release(alloc_slot, 2, SlotPoolKind::PersistentMeter, false);
        out_rec = it->second;
        return true;
    }

    MeterAssignmentRecord rec;
    rec.key = key;
    rec.local_proc_id = alloc_proc;
    rec.local_slot_id = alloc_slot;
    rec.meter_id = rep.meter_id;
    rec.meter_gen = rep.meter_gen;
    rec.map_state = MeterMapState::Unmapped;
    rec.availability = MeterAvailability::Unavailable;

    by_key_[key] = rec;
    by_meter_handle_[{rec.meter_id, rec.meter_gen}] = key;
    out_rec = rec;
    newly_assigned_out = true;
    metrics_.increment_counter("meter_assignments_created");
    return true;
}

void MeterEngine::set_strip_visibility(const MeterKey& key, bool visible) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_key_.find(key);
    if (it != by_key_.end()) {
        // Orthogonal to subscribed_0087 (Codex M0 Decision 2: hidden track may stay subscribed!).
        it->second.strip_visible_006f = visible;
    }
}

void MeterEngine::set_subscribed_0087(const MeterKey& key, bool subscribed) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_key_.find(key);
    if (it != by_key_.end()) {
        it->second.subscribed_0087 = subscribed;
        if (!subscribed) {
            it->second.availability = MeterAvailability::Unavailable;
            it->second.map_state = MeterMapState::Unmapped;
            it->second.local_map_gen = ++global_map_gen_;
            it->second.ring_256.clear();
            it->second.has_last_order = false;
        }
    }
}

void MeterEngine::apply_008d_delta(const wire::MeterDelta008D& delta, int64_t now_ms, int64_t remap_guard_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    global_map_gen_ += 1;
    const uint64_t cur_gen = global_map_gen_;

    auto evict_handle = [&](uint32_t mid, uint32_t mgen) {
        auto hit = by_meter_handle_.find({mid, mgen});
        if (hit == by_meter_handle_.end()) return;
        auto kit = by_key_.find(hit->second);
        if (kit == by_key_.end()) return;
        auto& rec = kit->second;
        if (rec.bucket >= 0) {
            auto bs = std::make_pair(rec.bucket, rec.slot_index);
            auto bit = by_bucket_slot_.find(bs);
            if (bit != by_bucket_slot_.end() && bit->second == rec.key) {
                by_bucket_slot_.erase(bit);
            }
        }
        rec.map_state = MeterMapState::Unmapped;
        rec.availability = MeterAvailability::Unavailable;
        rec.local_map_gen = cur_gen;
        rec.bucket = -1;
        rec.slot_index = 0;
        rec.ring_256.clear();
        rec.has_last_order = false;
    };

    for (const auto& [mid, mgen] : delta.removed) {
        evict_handle(mid, mgen);
    }
    for (const auto& inv : delta.rejected_invalid) {
        evict_handle(inv.meter_id, inv.meter_gen);
        metrics_.increment_counter("meter_008d_rejected_invalid");
    }

    for (const auto& add : delta.added) {
        auto hit = by_meter_handle_.find({add.meter_id, add.meter_gen});
        if (hit == by_meter_handle_.end()) continue;
        auto kit = by_key_.find(hit->second);
        if (kit == by_key_.end()) continue;
        auto& rec = kit->second;

        auto bs = std::make_pair(add.bucket, add.slot_index);
        bool slot_was_reused = false;
        auto prev_bs = by_bucket_slot_.find(bs);
        if (prev_bs != by_bucket_slot_.end() && !(prev_bs->second == rec.key)) {
            // Another track previously owned this exact (bucket, slot_index)!
            slot_was_reused = true;
            auto old_it = by_key_.find(prev_bs->second);
            if (old_it != by_key_.end()) {
                old_it->second.map_state = MeterMapState::Unmapped;
                old_it->second.availability = MeterAvailability::Unavailable;
                old_it->second.local_map_gen = cur_gen;
                old_it->second.ring_256.clear();
            }
        } else if (slot_last_wire_order_.count(bs) > 0) {
            slot_was_reused = true;
        }

        rec.bucket = add.bucket;
        rec.slot_index = add.slot_index;
        rec.format_raw = add.format_raw;
        rec.local_map_gen = cur_gen;
        rec.ring_256.clear();  // Pre-enqueue isolation: drop all old ring entries immediately!
        rec.availability = MeterAvailability::Unavailable;

        if (slot_was_reused && remap_guard_ms > 0) {
            // Codex M0 Decision 2 anti-flash guard:
            // Because EUBM UDP packets carry NO wire map_gen, pause this reused slot briefly and require
            // strictly monotonic post-remap frames before exposing readings to devices!
            rec.map_state = MeterMapState::RemappingPaused;
            rec.remap_unpause_after_ms = now_ms + remap_guard_ms;
            rec.remap_min_packets_to_skip = 1;
            rec.remap_seen_packets = 0;
            // Inherit previous slot wire order so any older/reordered UDP packet from the loud track is rejected!
            auto oit = slot_last_wire_order_.find(bs);
            if (oit != slot_last_wire_order_.end()) {
                rec.has_last_order = true;
                rec.last_frame = oit->second.first;
                rec.last_seq = oit->second.second;
            } else {
                rec.has_last_order = false;
            }
        } else {
            rec.map_state = MeterMapState::MappedActive;
            rec.has_last_order = false;
        }
        by_bucket_slot_[bs] = rec.key;
    }
}

bool MeterEngine::ingest_eubm_datagram(const uint8_t* data, size_t len,
                                       std::optional<uint32_t> expected_node_id,
                                       int64_t now_ms) {
    auto pkt = wire::parse_eubm_packet(data, len, expected_node_id);
    if (!pkt.has_value()) {
        std::lock_guard<std::mutex> lk(mu_);
        packets_invalid_ += 1;
        metrics_.increment_counter("eubm_packets_invalid");
        return false;
    }

    std::lock_guard<std::mutex> lk(mu_);
    const auto ord = std::make_pair(pkt->frame, pkt->seq);
    for (const auto& sd : pkt->slots) {
        auto bs = std::make_pair(static_cast<int32_t>(pkt->bucket), sd.slot_index);
        auto bit = by_bucket_slot_.find(bs);
        if (bit == by_bucket_slot_.end()) continue;
        auto kit = by_key_.find(bit->second);
        if (kit == by_key_.end()) continue;
        auto& rec = kit->second;
        if (!rec.subscribed_0087 || rec.map_state == MeterMapState::Unmapped) continue;

        // Anti-flash remap pause gate: reject any stale UDP packet arriving during remap guard window,
        // and allow clean baseline re-sync after the guard window expires (in case Pro Tools restarted
        // frame/seq numbering on a reused slot after 0x0087 unsub->resub!).
        if (rec.map_state == MeterMapState::RemappingPaused) {
            if (rec.has_last_order && ord < std::make_pair(rec.last_frame, rec.last_seq) &&
                now_ms < rec.remap_unpause_after_ms) {
                rec.dropped_out_of_order_packets += 1;
                rec.dropped_stale_remap_packets += 1;
                metrics_.increment_counter("eubm_packets_out_of_order");
                continue;
            }
            rec.remap_seen_packets += 1;
            if (now_ms < rec.remap_unpause_after_ms || rec.remap_seen_packets <= rec.remap_min_packets_to_skip) {
                rec.dropped_stale_remap_packets += 1;
                rec.availability = MeterAvailability::Unavailable;
                rec.has_last_order = true;
                rec.last_frame = pkt->frame;
                rec.last_seq = pkt->seq;
                slot_last_wire_order_[bs] = ord;
                metrics_.increment_counter("eubm_dropped_remap_guard");
                continue;
            }
            rec.map_state = MeterMapState::MappedActive;
            rec.has_last_order = false;  // Accept first fresh post-guard packet as new baseline!
        }

        // Frame/seq monotonicity check (rejects duplicates and out-of-order late packets BEFORE ring enqueue!).
        if (rec.has_last_order) {
            const auto prev = std::make_pair(rec.last_frame, rec.last_seq);
            if (ord == prev) {
                rec.dropped_duplicate_packets += 1;
                metrics_.increment_counter("eubm_packets_duplicate");
                continue;
            }
            if (ord < prev) {
                rec.dropped_out_of_order_packets += 1;
                metrics_.increment_counter("eubm_packets_out_of_order");
                continue;
            }
        }

        auto decoded = wire::decode_eubm_slot_reading(sd, rec.format_raw);
        if (decoded.status == wire::DecodedMeterReading::Status::InvalidNonFinite ||
            decoded.status == wire::DecodedMeterReading::Status::Truncated) {
            packets_invalid_ += 1;
            metrics_.increment_counter("eubm_samples_invalid_nonfinite");
            continue;
        }

        rec.has_last_order = true;
        rec.last_frame = pkt->frame;
        rec.last_seq = pkt->seq;
        slot_last_wire_order_[bs] = ord;

        if (decoded.status == wire::DecodedMeterReading::Status::SentinelUninitialized) {
            rec.availability = MeterAvailability::Unavailable;
            continue;
        }
        if (decoded.status == wire::DecodedMeterReading::Status::Stale || decoded.primary_legs_db.empty()) {
            continue;
        }

        float v0 = decoded.primary_legs_db[0];
        rec.latest_db = v0;
        rec.availability = (decoded.status == wire::DecodedMeterReading::Status::SilenceFloor)
                               ? MeterAvailability::SilenceFloor
                               : MeterAvailability::Available;

        // Uncapped live counter + bounded 256-sample ring (only current local_map_gen enters ring!).
        rec.total_valid_updates += 1;
        if (rec.ring_256.size() >= kRingCapacity) {
            rec.ring_256.pop_front();
        }
        rec.ring_256.push_back(MeterSamplePoint{
            rec.local_map_gen, pkt->frame, pkt->seq, v0, now_ms
        });
    }
    return true;
}

MeterValidationReport MeterEngine::validate_targets(
    uint64_t conn_epoch,
    uint64_t session_instance_id,
    const std::vector<RequestedMeterTarget>& requested,
    const std::vector<std::pair<std::string, uint32_t>>& returned_guid_funcs) const {
    std::lock_guard<std::mutex> lk(mu_);
    MeterValidationReport rep;
    rep.requested_targets = requested.size();

    if (requested.empty()) {
        rep.errors.push_back("no_requested_targets");
        return rep;
    }

    // P1-1: Strict per-(guid, func) duplicate & unknown role detection!
    std::set<std::pair<std::string, uint32_t>> req_set;
    for (const auto& r : requested) req_set.insert({r.track_guid, r.meter_func});

    std::map<std::pair<std::string, uint32_t>, size_t> ret_counts;
    for (const auto& gf : returned_guid_funcs) {
        ret_counts[gf] += 1;
        if (req_set.count(gf) == 0) {
            rep.errors.push_back("unknown_role:" + gf.first + ":" + std::to_string(gf.second));
        }
    }
    for (const auto& [gf, cnt] : ret_counts) {
        if (cnt > 1) {
            rep.errors.push_back("duplicate_role:" + gf.first + ":" + std::to_string(gf.second));
        }
    }

    bool all_mapped = true;
    bool all_valid = true;
    bool all_calibrated = true;

    for (const auto& r : requested) {
        auto gf = std::make_pair(r.track_guid, r.meter_func);
        if (ret_counts[gf] == 0) {
            all_mapped = false;
            rep.errors.push_back("missing_role:" + r.track_guid + ":" + std::to_string(r.meter_func));
            continue;
        }
        // Find matching active record for (conn_epoch, session_instance_id, guid, func)
        const MeterAssignmentRecord* found = nullptr;
        for (const auto& [k, rec] : by_key_) {
            if (k.conn_epoch == conn_epoch &&
                k.session_instance_id == session_instance_id &&
                k.track_guid == r.track_guid &&
                k.meter_func == r.meter_func) {
                found = &rec;
                break;
            }
        }
        if (!found || found->map_state != MeterMapState::MappedActive) {
            all_mapped = false;
            rep.errors.push_back("unmapped_target:" + r.track_guid + ":" + std::to_string(r.meter_func));
            continue;
        }
        rep.matched_targets += 1;
        if (found->total_valid_updates == 0 || found->availability == MeterAvailability::Unavailable) {
            all_valid = false;
            rep.errors.push_back("zero_valid_updates:" + r.track_guid + ":" + std::to_string(r.meter_func));
            continue;
        }
        if (r.expected_db.has_value()) {
            float err = std::fabs(found->latest_db - *r.expected_db);
            if (err > r.tolerance_db) {
                all_calibrated = false;
                rep.errors.push_back("calibration_out_of_tolerance:" + r.track_guid + ":" +
                                     std::to_string(r.meter_func) + ":got=" + std::to_string(found->latest_db));
            }
        }
    }

    rep.mapped_ok = all_mapped && rep.errors.empty();
    rep.valid_updates_ok = all_valid;
    rep.calibrated_ok = all_calibrated;
    rep.ok = rep.errors.empty() && rep.mapped_ok && rep.valid_updates_ok && rep.calibrated_ok;
    return rep;
}

std::optional<MeterAssignmentRecord> MeterEngine::get_record(const MeterKey& key) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = by_key_.find(key);
    if (it == by_key_.end()) return std::nullopt;
    return it->second;
}

UdpEndpointState MeterEngine::endpoint_state() const {
    std::lock_guard<std::mutex> lk(mu_);
    return ep_state_;
}

uint16_t MeterEngine::bound_udp_port() const {
    std::lock_guard<std::mutex> lk(mu_);
    return udp_port_;
}

size_t MeterEngine::assignment_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return by_key_.size();
}

uint64_t MeterEngine::packets_invalid() const {
    std::lock_guard<std::mutex> lk(mu_);
    return packets_invalid_;
}

}  // namespace opendof::core
