#include "core/engine.hpp"
#include "common/str_utils.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace opendof::core {

// ============================================================================
// Advanced EUCON Core Features:
//   1. Automation Mode (role=19, 12-entry table)
//   2. Pan Readback (mode=5 + TSIL)
//   3. AAX Plugins (list, catalog, mount/unmount, bypass, window, params + TSIL)
//   4. Sends (A-J) & I/O Routing (list, options, assign with NO blind retry, level)
//   5. Full 1,211 Global Command Tree (enumerate + execute)
// ============================================================================

namespace {

using common::to_lower_copy;
using common::trim_copy;

int parse_auto_mode_index(const std::string& mode_name_or_idx) {
    std::string low = to_lower_copy(trim_copy(mode_name_or_idx));
    if (low == "0" || low == "off") return 0;
    if (low == "1" || low == "read") return 1;
    if (low == "2" || low == "write") return 2;
    if (low == "3" || low == "touch") return 3;
    if (low == "4" || low == "latch") return 4;
    if (low == "5" || low == "touch/latch" || low == "touch_latch") return 5;
    return -1;
}

}  // namespace

std::optional<std::string> EuDOFEngine::read_automation_mode(const TrackKey& track) {
    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (const auto& t : dry_tracks_) {
            if (t.key == track) return t.automation_mode.empty() ? "Read" : t.automation_mode;
        }
        return std::nullopt;
    }

    auto ctrl = resolve_track_control(track, 14u, wire::PT_ROLE_AUTO_MODE);
    if (!ctrl.has_value()) return std::nullopt;

    std::string aguid;
    std::vector<wire::ValueTableEntry> atbl;
    {
        std::lock_guard<std::mutex> lk(tables_mu_);
        aguid = auto_table_guid_;
        atbl = auto_table_;
    }
    if (aguid.empty() || atbl.empty()) return std::nullopt;

    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) return std::nullopt;
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);

    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, ctrl->handle_id, ctrl->handle_gen,
                            our_node_id_, ctrl->node_type ? ctrl->node_type : 13u, 14u, *sl),
                        wire::IFACE_ENGINE, 0x002F);
    std::string uerr;
    if (!wire_send_tcp(wire::build_unbind_control_0088(
                           pt_node_id_, ctrl->handle_id, ctrl->handle_gen, our_node_id_, *sl), uerr)) {
        guard.mark_unsafe();
    }
    if (!r2f.has_value()) return std::nullopt;

    auto idx = wire::decode_enum_002f_reply(r2f->payload, aguid, static_cast<uint16_t>(atbl.size() - 1));
    if (!idx.has_value() || *idx >= atbl.size()) return std::nullopt;
    std::string lbl = trim_copy(atbl[*idx].long_label);
    if (lbl.empty()) lbl = trim_copy(atbl[*idx].med_label);
    if (!lbl.empty()) topology_.update_track_live_auto_mode(track, lbl);
    return lbl.empty() ? std::nullopt : std::optional<std::string>(lbl);
}

AutoModeResult EuDOFEngine::set_automation_mode(const TrackKey& track, const std::string& mode_name_or_idx) {
    AutoModeResult res;
    int mode_idx = parse_auto_mode_index(mode_name_or_idx);
    if (mode_idx < 0 || mode_idx > 5) {
        res.status = "invalid_mode";
        return res;
    }
    static const char* kModeLabels[6] = {"Off", "Read", "Write", "Touch", "Latch", "Touch/Latch"};

    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& t : dry_tracks_) {
            if (t.key == track) {
                t.automation_mode = kModeLabels[mode_idx];
                res.ok = true;
                res.status = "dry_run_confirmed";
                res.readback_index = mode_idx;
                res.readback_label = kModeLabels[mode_idx];
                return res;
            }
        }
        res.status = "track_not_found";
        return res;
    }

    auto ctrl = resolve_track_control(track, 14u, wire::PT_ROLE_AUTO_MODE);
    if (!ctrl.has_value()) {
        res.status = "unavailable";
        return res;
    }
    auto tok = topology_.issue_token(track, ctrl->handle_id, ctrl->handle_gen);
    if (!topology_.validate_token(tok).valid) {
        res.status = "stale_token";
        return res;
    }

    std::string err;
    if (!wire_send_tcp(wire::build_control_value_0046(
                           pt_node_id_, ctrl->handle_id, ctrl->handle_gen,
                           our_node_id_, static_cast<uint32_t>(mode_idx), 0u, 1u, wire_seq_.fetch_add(1)), err)) {
        res.status = "wire_send_failed";
        return res;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));

    std::string aguid;
    std::vector<wire::ValueTableEntry> atbl;
    {
        std::lock_guard<std::mutex> lk(tables_mu_);
        aguid = auto_table_guid_;
        atbl = auto_table_;
    }
    if (!aguid.empty() && !atbl.empty()) {
        auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
        if (sl.has_value()) {
            ScopedTempSlot guard(allocator_, *sl, 2);
            topology_.register_known_aux_range(*sl, 2);
            auto r2f = rpc_call(wire::build_bind_control_002f(
                                    pt_node_id_, ctrl->handle_id, ctrl->handle_gen,
                                    our_node_id_, ctrl->node_type ? ctrl->node_type : 13u, 14u, *sl),
                                wire::IFACE_ENGINE, 0x002F);
            std::string uerr;
            if (!wire_send_tcp(wire::build_unbind_control_0088(
                                   pt_node_id_, ctrl->handle_id, ctrl->handle_gen, our_node_id_, *sl), uerr)) {
                guard.mark_unsafe();
            }
            if (r2f.has_value()) {
                auto rb = wire::decode_enum_002f_reply(r2f->payload, aguid, static_cast<uint16_t>(atbl.size() - 1));
                if (rb.has_value()) {
                    res.readback_index = static_cast<int>(*rb);
                    res.readback_label = trim_copy(atbl[*rb].long_label);
                    res.ok = (*rb == static_cast<uint16_t>(mode_idx));
                    res.status = res.ok ? "protocol_readback_confirmed" : "protocol_readback_mismatch";
                    if (!res.readback_label.empty()) topology_.update_track_live_auto_mode(track, res.readback_label);
                    return res;
                }
            }
        }
    }
    res.status = "request_sent";
    return res;
}

std::vector<PluginParamInfo> EuDOFEngine::get_pan_params(const TrackKey& track) {
    std::vector<PluginParamInfo> out;
    if (dry_run_) {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = dry_pan_params_.find(track);
        if (it != dry_pan_params_.end()) return it->second;
        return out;
    }

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return out;
    auto rh_pan = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 5u, 6, 80);
    if (!rh_pan.has_value()) return out;

    uint32_t cnt = std::max<uint32_t>(16u, get_subblock_param_count_live(rh_pan->first, rh_pan->second));
    uint32_t nslots = std::min<uint32_t>(cnt, 64u);

    // Use ONE dedicated persistent slot_base for the active panner subblock per epoch, and cleanly
    // deactivate the previous panner subblock (Attr 0x0C = 0 -> 1) so Pro Tools reliably streams
    // live TSIL updates for BOTH Left and Right channels of the selected track!
    uint32_t prev_hid = 0, prev_gen = 0, slot_base = 0;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        if (pan_subblock_slot_base_ == 0) {
            auto b = allocator_.allocate(72u, SlotPoolKind::PersistentStrip);
            if (b.has_value()) {
                pan_subblock_slot_base_ = *b;
                topology_.register_known_aux_range(*b, 72u);
            }
        }
        slot_base = pan_subblock_slot_base_;
        prev_hid = active_pan_blk_hid_;
        prev_gen = active_pan_blk_gen_;
    }
    if (slot_base == 0) return out;

    // Clear any stale TSIL cache entries for this track's previous panner parameters so that
    // any parameter Pro Tools does not re-flood after 0x0041+0x0046 gets authoritative 0x002F readback!
    {
        std::vector<uint32_t> stale_ids;
        {
            std::lock_guard<std::mutex> plk(pan_watch_mu_);
            auto cit = cached_pan_params_.find(track);
            if (cit != cached_pan_params_.end()) {
                for (const auto& cp : cit->second) {
                    if (cp.tsil_id != 0) stale_ids.push_back(cp.tsil_id);
                    if (cp.handle_id != 0) stale_ids.push_back(cp.handle_id);
                }
            }
        }
        if (!stale_ids.empty()) {
            std::lock_guard<std::mutex> lk(tsil_mu_);
            for (uint32_t id : stale_ids) tsil_cache_.erase(id);
        }
    }

    if (prev_hid != 0) {
        std::string derr;
        wire_send_tcp(wire::build_surface_attr_0046(
                          pt_node_id_, prev_hid, prev_gen, our_node_id_, slot_base, 0x0Cu, 0u), derr);
    }

    auto r41 = rpc_call(wire::build_bind_subblock_0041(
                            pt_node_id_, rh_pan->first, rh_pan->second, our_node_id_, nslots, slot_base),
                        wire::IFACE_ENGINE, 0x0041);
    if (!r41.has_value()) return out;
    {
        std::string aerr;
        wire_send_tcp(wire::build_activate_subblock_0046(
                          pt_node_id_, rh_pan->first, rh_pan->second, our_node_id_, slot_base, wire_seq_.fetch_add(1)), aerr);
    }
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        active_pan_blk_hid_ = rh_pan->first;
        active_pan_blk_gen_ = rh_pan->second;
    }

    auto slots = wire::parse_0041_slots(r41->payload, pt_node_id_);
    std::this_thread::sleep_for(std::chrono::milliseconds(160));

    uint32_t trk_idx = 0;
    if (auto ts = topology_.find_track_by_key(track); ts.has_value()) trk_idx = ts->index;

    // Collect indices that did not receive a TSIL update so we can authoritatively cold-read them via 0x002F!
    std::vector<size_t> missing_tsil_indices;
    {
        std::lock_guard<std::mutex> lk(tsil_mu_);
        std::lock_guard<std::mutex> tlk(tables_mu_);
        for (const auto& s : slots) {
            if (s.name.empty()) continue;
            PluginParamInfo info;
            info.index = s.index;
            info.name = s.name;
            info.short_names = s.short_names;
            info.handle_id = s.handle_id;
            info.handle_gen = s.handle_gen;
            info.tsil_id = s.tsil_id;
            info.vt_guid = s.vt_guid;

            // Resolve exact table max_val & enum choices from Pro Tools' 0x0007 value tables!
            const std::vector<wire::ValueTableEntry>* tbl_ptr = nullptr;
            if (!s.vt_guid.empty()) {
                auto tit = all_tables_.find(s.vt_guid);
                if (tit != all_tables_.end() && !tit->second.empty()) {
                    tbl_ptr = &tit->second;
                    info.max_val = static_cast<uint32_t>(tit->second.size() - 1);
                    if (tit->second.size() <= 16) {
                        for (const auto& e : tit->second) {
                            std::string lbl = trim_copy(e.long_label);
                            if (lbl.empty()) lbl = trim_copy(e.med_label);
                            info.choices.push_back(std::move(lbl));
                        }
                    }
                }
            }
            if (info.max_val == 0) {
                std::string low = to_lower_copy(info.name);
                if (low.find("lfe") != std::string::npos) info.max_val = 1023;
                else if (low == "pan" || low == "front" || low == "rear" || low.find("front") != std::string::npos ||
                         low.find("rear") != std::string::npos || low.find("pan") != std::string::npos) info.max_val = 200;
                else info.max_val = 100;
            }

            auto it = (s.tsil_id != 0) ? tsil_cache_.find(s.tsil_id) : tsil_cache_.end();
            if (it == tsil_cache_.end()) it = tsil_cache_.find(s.handle_id);
            if (it != tsil_cache_.end()) {
                info.has_value = true;
                info.display = it->second.display;
                info.short_display = it->second.short_display;
                info.fval = it->second.fval;
                info.raw_int = (it->second.kind == wire::TsilUpdate::Kind::Float && info.max_val > 0)
                                   ? static_cast<uint32_t>(std::lround(std::clamp(it->second.fval, 0.0f, 1.0f) * static_cast<float>(info.max_val)))
                                   : it->second.raw_int;
            } else {
                missing_tsil_indices.push_back(out.size());
            }
            // Look up human-readable display string from 0x0007 table if TSIL sent index-only!
            if (info.has_value && info.display.empty() && tbl_ptr && info.raw_int < tbl_ptr->size()) {
                info.display = trim_copy((*tbl_ptr)[info.raw_int].long_label);
                if (info.display.empty()) info.display = trim_copy((*tbl_ptr)[info.raw_int].med_label);
            }
            out.push_back(std::move(info));
        }
    }

    // Authoritative 0x002F cold-readback for any panner parameter whose initial TSIL didn't flood!
    // Ensures BOTH Left & Right channels on Stereo Surround / Atmos tracks ALWAYS show 100% true Pro Tools values!
    for (size_t idx : missing_tsil_indices) {
        auto& p = out[idx];
        if (p.vt_guid.empty() || p.handle_id == 0) continue;
        auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
        if (!sl.has_value()) break;
        ScopedTempSlot guard(allocator_, *sl, 2);
        topology_.register_known_aux_range(*sl, 2);
        auto r2f = rpc_call(wire::build_bind_control_002f(
                                pt_node_id_, p.handle_id, p.handle_gen, our_node_id_, 7u, 0u, *sl),
                            wire::IFACE_ENGINE, 0x002F, 1500);
        std::string uerr;
        if (!wire_send_tcp(wire::build_unbind_control_0088(
                               pt_node_id_, p.handle_id, p.handle_gen, our_node_id_, *sl), uerr)) {
            guard.mark_unsafe();
        }
        if (r2f.has_value()) {
            uint16_t max_i = static_cast<uint16_t>(std::min<uint32_t>(p.max_val > 0 ? p.max_val : 1023u, 65535u));
            if (auto rb = wire::decode_enum_002f_reply(r2f->payload, p.vt_guid, max_i); rb.has_value()) {
                p.raw_int = *rb;
                p.has_value = true;
                std::lock_guard<std::mutex> tlk(tables_mu_);
                auto tit = all_tables_.find(p.vt_guid);
                if (tit != all_tables_.end() && p.raw_int < tit->second.size()) {
                    p.display = trim_copy(tit->second[p.raw_int].long_label);
                    if (p.display.empty()) p.display = trim_copy(tit->second[p.raw_int].med_label);
                }
            }
        }
    }

    // Disambiguate duplicate "LFE" names on Stereo Surround tracks (Pro Tools exposes "LFE" twice: Left & Right!)
    bool has_left_front = false, has_right_front = false;
    int lfe_count = 0;
    for (const auto& p : out) {
        std::string l = to_lower_copy(p.name);
        if (l == "left front") has_left_front = true;
        else if (l == "right front") has_right_front = true;
        else if (l == "lfe") ++lfe_count;
    }
    if (has_left_front && has_right_front && lfe_count >= 2) {
        int seen = 0;
        for (auto& p : out) {
            if (to_lower_copy(p.name) == "lfe") {
                p.name = (seen++ == 0) ? "Left LFE" : "Right LFE";
            }
        }
    }

    // Register watched panner parameters so live Pro Tools TSIL pushes stream straight to Web Panner!
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        cached_pan_params_[track] = out;
        for (const auto& p : out) {
            uint32_t key = (p.tsil_id != 0) ? p.tsil_id : p.handle_id;
            if (key != 0) {
                watched_pan_by_tsil_[key] = {track, trk_idx, p.name, p.handle_id, p.handle_gen,
                                             p.tsil_id, p.vt_guid, p.max_val};
            }
        }
    }
    return out;
}

bool EuDOFEngine::set_pan_2d_touch(const TrackKey& track, bool touch_on, const std::string& channel) {
    if (dry_run_) return true;
    std::vector<PluginParamInfo> params;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = cached_pan_params_.find(track);
        if (it != cached_pan_params_.end()) params = it->second;
    }
    if (params.empty()) params = get_pan_params(track);

    auto find_exact = [&](const std::string& target_low) -> const PluginParamInfo* {
        for (const auto& p : params) {
            if (to_lower_copy(p.name) == target_low) return &p;
        }
        return nullptr;
    };

    auto tok = topology_.issue_token(track);
    if (!topology_.validate_token(tok).valid) return false;

    auto send_t = [&](uint32_t hid, uint32_t gen) {
        QueuedWriteItem it;
        it.kind = touch_on ? QueueItemKind::TouchBegin : QueueItemKind::TouchEnd;
        it.idempotency = WriteIdempotency::NonIdempotent;
        it.token = tok;
        it.token.target_hid = hid;
        it.token.target_gen = gen;
        it.enqueued_mono_ms = platform_->monotonic_ms();
        it.wire_frame = wire::build_control_value_0046(
            pt_node_id_, hid, gen, our_node_id_,
            touch_on ? 1u : 0u, 1u, 1u, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(it));
    };

    // Stereo Surround / Atmos Object: touch Left or Right Front + Front/Rear directly!
    const auto* lf = find_exact("left front");
    const auto* lfr = find_exact("left front/rear");
    const auto* rf = find_exact("right front");
    const auto* rfr = find_exact("right front/rear");
    std::string ch = to_lower_copy(channel);
    if (lf && lfr && rf && rfr) {
        if (ch == "right") {
            send_t(rf->handle_id, rf->handle_gen);
            send_t(rfr->handle_id, rfr->handle_gen);
        } else {
            send_t(lf->handle_id, lf->handle_gen);
            send_t(lfr->handle_id, lfr->handle_gen);
        }
        return true;
    }

    // Mono Surround: touch Front + Front/Rear (exact mode-5 handles!)
    const auto* f = find_exact("front");
    const auto* fr = find_exact("front/rear");
    if (f) send_t(f->handle_id, f->handle_gen);
    if (fr) send_t(fr->handle_id, fr->handle_gen);
    if (!f && !fr) {
        auto axes = resolve_pan_axes_live(track);
        if (axes.pan_primary) send_t(axes.pan_primary->handle_id, axes.pan_primary->handle_gen);
        if (axes.front_rear) send_t(axes.front_rear->handle_id, axes.front_rear->handle_gen);
    }
    return true;
}

bool EuDOFEngine::set_pan_2d_xy(const TrackKey& track, int32_t x_0_100, int32_t y_0_100,
                                bool auto_touch, const std::string& channel) {
    // Canonical coordinate convention: x=0 Left..100 Right, y=100 Front (top)..0 Rear (bottom).
    uint32_t cx = static_cast<uint32_t>(std::clamp(x_0_100, 0, 100));
    uint32_t cy = static_cast<uint32_t>(std::clamp(y_0_100, 0, 100));
    std::string ch = to_lower_copy(channel);

    if (dry_run_) {
        uint32_t trk_idx = 0;
        {
            std::lock_guard<std::mutex> slk(state_mu_);
            for (const auto& t : dry_tracks_) {
                if (t.key == track) { trk_idx = t.index; break; }
            }
        }
        std::vector<HostFeedbackEvent> evs;
        int64_t now_ms = platform_->monotonic_ms();
        {
            std::lock_guard<std::mutex> plk(pan_watch_mu_);
            auto it = dry_pan_params_.find(track);
            if (it != dry_pan_params_.end()) {
                auto emit_upd = [&](PluginParamInfo& p, uint32_t v) {
                    p.raw_int = v;
                    int sv = static_cast<int>(v) - 100;
                    p.display = std::to_string(sv);
                    HostFeedbackEvent ev;
                    ev.kind = HostFeedbackEvent::Kind::PanParamChanged;
                    ev.track = track; ev.track_index = trk_idx; ev.switch_name = p.name;
                    ev.raw_int = p.raw_int; ev.max_val = p.max_val; ev.display_text = p.display; ev.event_mono_ms = now_ms;
                    evs.push_back(std::move(ev));
                };
                bool is_st = false;
                for (const auto& p : it->second) {
                    if (to_lower_copy(p.name) == "left front") { is_st = true; break; }
                }
                if (is_st) {
                    std::string pfx = (ch == "right") ? "right " : "left ";
                    std::string opp = (ch == "right") ? "left " : "right ";
                    bool linked = false, inv_pan = false, inv_fr = false;
                    for (const auto& p : it->second) {
                        std::string l = to_lower_copy(p.name);
                        if (l == "link") linked = (p.raw_int != 0);
                        else if (l == "inverse pan") inv_pan = (p.raw_int != 0);
                        else if (l == "front/rear inverse") inv_fr = (p.raw_int != 0);
                    }
                    uint32_t x_raw = cx * 2u;
                    uint32_t y_raw = cy * 2u;
                    for (auto& p : it->second) {
                        std::string l = to_lower_copy(p.name);
                        if (l == pfx + "front") emit_upd(p, x_raw);
                        else if (l == pfx + "front/rear") emit_upd(p, y_raw);
                        else if (linked && l == opp + "front") emit_upd(p, inv_pan ? (200u - x_raw) : x_raw);
                        else if (linked && l == opp + "front/rear") emit_upd(p, inv_fr ? (200u - y_raw) : y_raw);
                    }
                } else {
                    for (auto& p : it->second) {
                        std::string l = to_lower_copy(p.name);
                        if (l == "front" || l == "pan" || l == "rear") emit_upd(p, cx * 2u);
                        else if (l == "front/rear") emit_upd(p, cy * 2u);
                    }
                }
            }
        }
        for (const auto& ev : evs) emit_feedback(ev);
        return true;
    }

    auto tok = topology_.issue_token(track);
    if (!topology_.validate_token(tok).valid) return false;

    std::vector<PluginParamInfo> params;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = cached_pan_params_.find(track);
        if (it != cached_pan_params_.end()) params = it->second;
    }
    if (params.empty()) params = get_pan_params(track);

    auto find_exact = [&](const std::string& target_low) -> const PluginParamInfo* {
        for (const auto& p : params) {
            if (to_lower_copy(p.name) == target_low) return &p;
        }
        return nullptr;
    };

    if (auto_touch) set_pan_2d_touch(track, true, channel);

    // 1. Stereo Surround / Stereo Atmos Object: write Left (or Right) Front & Front/Rear axes directly!
    //    Pro Tools natively applies Link / Inverse Pan / Rear Inverse / Front-Rear Inverse and pushes TSIL back!
    const auto* lf = find_exact("left front");
    const auto* lfr = find_exact("left front/rear");
    const auto* rf = find_exact("right front");
    const auto* rfr = find_exact("right front/rear");
    if (lf && lfr && rf && rfr) {
        const auto* px = (ch == "right") ? rf : lf;
        const auto* py = (ch == "right") ? rfr : lfr;
        uint32_t x_raw = static_cast<uint32_t>(std::lround((static_cast<double>(cx) / 100.0) * (px->max_val ? px->max_val : 200u)));
        uint32_t y_raw = static_cast<uint32_t>(std::lround((static_cast<double>(cy) / 100.0) * (py->max_val ? py->max_val : 200u)));
        auto enqueue_axis = [&](const PluginParamInfo* p, uint32_t val, const std::string& ckey) {
            QueuedWriteItem it;
            it.coalesce_key = ckey;
            it.kind = QueueItemKind::ContinuousValue;
            it.idempotency = WriteIdempotency::IdempotentCoalescable;
            it.token = tok;
            it.token.target_hid = p->handle_id;
            it.token.target_gen = p->handle_gen;
            it.enqueued_mono_ms = platform_->monotonic_ms();
            it.wire_frame = wire::build_control_value_0046(
                pt_node_id_, p->handle_id, p->handle_gen, our_node_id_,
                val, 0u, 1u, wire_seq_.fetch_add(1));
            send_queue_.enqueue(std::move(it));
        };
        enqueue_axis(px, x_raw, "panx:" + track.guid + ":" + ch);
        enqueue_axis(py, y_raw, "pany:" + track.guid + ":" + ch);
        if (auto_touch) {
            std::this_thread::sleep_for(std::chrono::milliseconds(35));
            set_pan_2d_touch(track, false, channel);
        }
        return true;
    }

    // 2. Mono Surround / Atmos Bed: write p23=56 with exact Pro Tools orientation (pt_cy=0 Front, pt_cy=100 Rear!)
    auto p2d = resolve_track_control(track, 56u);
    if (p2d.has_value()) {
        uint32_t pt_cy = 100u - cy;  // Verified by map712.log: cy=0 -> Front (+100), cy=100 -> Rear (-100)!
        uint32_t enc = pt_cy * 101u + cx;
        QueuedWriteItem it;
        it.coalesce_key = "pan2d:" + track.guid;
        it.kind = QueueItemKind::ContinuousValue;
        it.idempotency = WriteIdempotency::IdempotentCoalescable;
        it.token = tok;
        it.token.target_hid = p2d->handle_id;
        it.token.target_gen = p2d->handle_gen;
        it.enqueued_mono_ms = platform_->monotonic_ms();
        it.wire_frame = wire::build_control_value_0046(
            pt_node_id_, p2d->handle_id, p2d->handle_gen, our_node_id_,
            enc, 0u, 1u, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(it));
    } else {
        auto axes = resolve_pan_axes_live(track);
        if (axes.pan_primary.has_value()) {
            QueuedWriteItem it;
            it.coalesce_key = "pan:" + track.guid;
            it.kind = QueueItemKind::ContinuousValue;
            it.idempotency = WriteIdempotency::IdempotentCoalescable;
            it.token = tok;
            it.token.target_hid = axes.pan_primary->handle_id;
            it.token.target_gen = axes.pan_primary->handle_gen;
            it.enqueued_mono_ms = platform_->monotonic_ms();
            it.wire_frame = wire::build_control_value_0046(
                pt_node_id_, axes.pan_primary->handle_id, axes.pan_primary->handle_gen, our_node_id_,
                cx * 2u, 0u, 1u, wire_seq_.fetch_add(1));
            send_queue_.enqueue(std::move(it));
        } else {
            if (auto_touch) set_pan_2d_touch(track, false, channel);
            return false;
        }
    }
    if (auto_touch) {
        std::this_thread::sleep_for(std::chrono::milliseconds(35));
        set_pan_2d_touch(track, false, channel);
    }
    return true;
}

bool EuDOFEngine::set_pan_param_touch(const TrackKey& track, const std::string& param_name, bool touch_on) {
    if (dry_run_) return true;
    std::vector<PluginParamInfo> params;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = cached_pan_params_.find(track);
        if (it != cached_pan_params_.end()) params = it->second;
    }
    if (params.empty()) params = get_pan_params(track);

    std::string q = to_lower_copy(trim_copy(param_name));
    const PluginParamInfo* hit = nullptr;
    for (const auto& p : params) {
        if (to_lower_copy(p.name) == q) { hit = &p; break; }
    }
    if (!hit) {
        for (const auto& p : params) {
            if (!q.empty() && to_lower_copy(p.name).find(q) != std::string::npos) { hit = &p; break; }
        }
    }
    if (!hit) return false;

    auto tok = topology_.issue_token(track, hit->handle_id, hit->handle_gen);
    if (!topology_.validate_token(tok).valid) return false;

    QueuedWriteItem it;
    it.kind = touch_on ? QueueItemKind::TouchBegin : QueueItemKind::TouchEnd;
    it.idempotency = WriteIdempotency::NonIdempotent;
    it.token = tok;
    it.enqueued_mono_ms = platform_->monotonic_ms();
    it.wire_frame = wire::build_control_value_0046(
        pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_,
        touch_on ? 1u : 0u, 1u, 1u, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(it));
    return true;
}

PluginActionResult EuDOFEngine::set_pan_param_value(const TrackKey& track, const std::string& param_name,
                                                    uint32_t raw_val, bool auto_touch, bool allow_size_zero) {
    PluginActionResult res;
    std::string q = to_lower_copy(trim_copy(param_name));

    if (dry_run_) {
        uint32_t trk_idx = 0;
        {
            std::lock_guard<std::mutex> slk(state_mu_);
            for (const auto& t : dry_tracks_) {
                if (t.key == track) { trk_idx = t.index; break; }
            }
        }
        std::optional<HostFeedbackEvent> ev_opt;
        {
            std::lock_guard<std::mutex> plk(pan_watch_mu_);
            auto it = dry_pan_params_.find(track);
            if (it == dry_pan_params_.end()) { res.status = "track_not_found"; return res; }
            // Codex R2 Divergence guard when Size > 0 (respects Left/Right/Mono channel)
            if (q.find("div") != std::string::npos && !allow_size_zero) {
                std::string want_sz = "size";
                if (q.rfind("left ", 0) == 0) want_sz = "left size";
                else if (q.rfind("right ", 0) == 0) want_sz = "right size";
                for (const auto& p : it->second) {
                    if (to_lower_copy(p.name) == want_sz && p.raw_int > 0) {
                        res.ok = false;
                        res.status = "blocked_by_size";
                        res.detail = "Divergence is locked while " + p.name + " > 0 (" + p.display + ")";
                        return res;
                    }
                }
            }
            PluginParamInfo* hit_p = nullptr;
            for (auto& p : it->second) {
                if (to_lower_copy(p.name) == q) { hit_p = &p; break; }
            }
            if (!hit_p && !q.empty()) {
                for (auto& p : it->second) {
                    if (to_lower_copy(p.name).find(q) != std::string::npos) { hit_p = &p; break; }
                }
            }
            if (hit_p) {
                auto& p = *hit_p;
                res.plugin_name = p.name;
                res.before_display = p.display;
                uint32_t clamped = std::min(raw_val, p.max_val > 0 ? p.max_val : 100u);
                p.raw_int = clamped;
                if (clamped < p.choices.size()) {
                    p.display = p.choices[clamped];
                } else if (to_lower_copy(p.name).find("lfe") != std::string::npos) {
                    if (clamped == 0) p.display = "--";
                    else {
                        char b[24];
                        float db = -60.0f + (static_cast<float>(clamped) / 1023.0f) * 60.0f;
                        std::snprintf(b, sizeof(b), "%+.1f dB", db);
                        p.display = b;
                    }
                } else if (p.max_val == 200) {
                    p.display = std::to_string(static_cast<int>(clamped) - 100);
                } else {
                    p.display = std::to_string(clamped);
                }
                res.after_display = p.display;
                res.ok = true;
                res.status = "dry_run_confirmed";
                HostFeedbackEvent ev;
                ev.kind = HostFeedbackEvent::Kind::PanParamChanged;
                ev.track = track; ev.track_index = trk_idx; ev.switch_name = p.name;
                ev.raw_int = p.raw_int; ev.max_val = p.max_val; ev.display_text = p.display;
                ev.event_mono_ms = platform_->monotonic_ms();
                ev_opt = std::move(ev);
            }
        }
        if (ev_opt.has_value()) emit_feedback(*ev_opt);
        if (!res.ok && res.status.empty()) res.status = "parameter_not_found";
        return res;
    }

    std::vector<PluginParamInfo> params;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = cached_pan_params_.find(track);
        if (it != cached_pan_params_.end()) params = it->second;
    }
    if (params.empty()) params = get_pan_params(track);

    const PluginParamInfo* hit = nullptr;
    for (const auto& p : params) {
        if (to_lower_copy(p.name) == q) { hit = &p; break; }
    }
    if (!hit && !q.empty()) {
        std::vector<const PluginParamInfo*> ms;
        for (const auto& p : params) {
            if (to_lower_copy(p.name).find(q) != std::string::npos) ms.push_back(&p);
        }
        if (ms.size() == 1) hit = ms.front();
        else if (ms.size() > 1) { res.status = "ambiguous_parameter"; return res; }
    }
    if (!hit) { res.status = "parameter_not_found"; return res; }

    // Codex R2 guard: Size > 0 disables all 3 Divergence axes in Pro Tools — check matching channel Size (Left/Right/Mono)!
    std::string hit_low = to_lower_copy(hit->name);
    if (hit_low.find("div") != std::string::npos && !allow_size_zero) {
        std::string want_size = "size";
        if (hit_low.rfind("left ", 0) == 0) want_size = "left size";
        else if (hit_low.rfind("right ", 0) == 0) want_size = "right size";
        for (const auto& p : params) {
            if (to_lower_copy(p.name) == want_size) {
                std::string sd = trim_copy(p.display);
                if (p.raw_int > 0 || (!sd.empty() && sd != "0" && sd != "0%" && sd != "0.0%" && sd != "0.0")) {
                    res.ok = false;
                    res.status = "blocked_by_size";
                    res.detail = "Divergence is disabled while " + p.name + " > 0; Size was NOT modified.";
                    return res;
                }
            }
        }
    }

    uint32_t clamped = (hit->max_val > 0) ? std::min(raw_val, hit->max_val) : raw_val;
    auto tok = topology_.issue_token(track, hit->handle_id, hit->handle_gen);
    if (!topology_.validate_token(tok).valid) { res.status = "stale_token"; return res; }

    res.plugin_name = hit->name;
    res.before_display = hit->display;

    if (auto_touch) {
        QueuedWriteItem ton;
        ton.kind = QueueItemKind::TouchBegin;
        ton.idempotency = WriteIdempotency::NonIdempotent;
        ton.token = tok;
        ton.enqueued_mono_ms = platform_->monotonic_ms();
        ton.hold_after_ms = 15;
        ton.wire_frame = wire::build_control_value_0046(
            pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, 1u, 1u, 1u, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(ton));
    }

    QueuedWriteItem val_it;
    val_it.coalesce_key = auto_touch ? "" : ("panparam:" + track.guid + ":" + hit->name);
    val_it.kind = QueueItemKind::ContinuousValue;
    val_it.idempotency = WriteIdempotency::IdempotentCoalescable;
    val_it.token = tok;
    val_it.enqueued_mono_ms = platform_->monotonic_ms();
    val_it.hold_after_ms = auto_touch ? 25 : 0;
    val_it.wire_frame = wire::build_control_value_0046(
        pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, clamped, 0u, 1u, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(val_it));

    if (auto_touch) {
        QueuedWriteItem toff;
        toff.kind = QueueItemKind::TouchEnd;
        toff.idempotency = WriteIdempotency::NonIdempotent;
        toff.token = tok;
        toff.enqueued_mono_ms = platform_->monotonic_ms();
        toff.wire_frame = wire::build_control_value_0046(
            pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, 0u, 1u, 1u, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(toff));
    }

    res.ok = true;
    res.status = "request_sent";
    return res;
}


}  // namespace opendof::core
