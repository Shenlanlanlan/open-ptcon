#include "core/topology_subscription.hpp"

#include <algorithm>
#include <set>

namespace opendof::core {

TopologyAndSubscriptionManager::TopologyAndSubscriptionManager(
    SlotAllocator& allocator, MetricsCollector& metrics, std::string client_id)
    : allocator_(allocator), metrics_(metrics) {
    id_.client_id = std::move(client_id);
}

void TopologyAndSubscriptionManager::begin_new_connection_epoch(uint64_t conn_epoch, uint64_t session_instance_id) {
    std::lock_guard<std::mutex> lk(mu_);
    id_.conn_epoch = conn_epoch;
    id_.session_instance_id = session_instance_id;
    id_.topology_rev = 0;
    topology_dirty_ = false;
    reconnect_escalation_ = false;
    last_session_root_hg_.reset();
    last_session_sig_.clear();
    current_tracks_.clear();
    active_by_track_.clear();
    active_slot_to_track_.clear();
    known_meter_slots_.clear();
    quarantined_by_slot_.clear();
    active_touches_.clear();
    allocator_.reset_for_new_epoch();
}

void TopologyAndSubscriptionManager::mark_topology_dirty() {
    std::lock_guard<std::mutex> lk(mu_);
    topology_dirty_ = true;
    id_.topology_rev += 1;
}

bool TopologyAndSubscriptionManager::is_topology_dirty() const {
    std::lock_guard<std::mutex> lk(mu_);
    return topology_dirty_;
}

TopologyDiffResult TopologyAndSubscriptionManager::apply_track_enumeration(
    const std::vector<TrackSnapshot>& new_tracks,
    std::optional<std::pair<uint32_t, uint32_t>> session_root_hg,
    const std::string& session_signature) {
    std::lock_guard<std::mutex> lk(mu_);
    TopologyDiffResult res;

    // Initial enumeration in this connection epoch.
    if (current_tracks_.empty() && active_by_track_.empty()) {
        current_tracks_ = new_tracks;
        last_session_root_hg_ = session_root_hg;
        if (!session_signature.empty()) last_session_sig_ = session_signature;
        if (id_.session_instance_id == 0) id_.session_instance_id = 1;
        id_.topology_rev += 1;
        topology_dirty_ = false;
        res.kind = TopologyChangeKind::InSessionEdit;
        res.new_session_instance_id = id_.session_instance_id;
        res.new_topology_rev = id_.topology_rev;
        return res;
    }

    // Build lookup sets.
    std::set<TrackKey> old_keys;
    for (const auto& t : current_tracks_) old_keys.insert(t.key);
    std::set<TrackKey> new_keys;
    for (const auto& t : new_tracks) new_keys.insert(t.key);

    // Check if anything actually changed (including order).
    bool exact_same = (current_tracks_.size() == new_tracks.size());
    if (exact_same) {
        for (size_t i = 0; i < current_tracks_.size(); ++i) {
            if (!(current_tracks_[i].key == new_tracks[i].key)) {
                exact_same = false;
                break;
            }
        }
    }

    // Determine SessionSwitch vs InSessionEdit conservatively:
    // 1. Session root (hid, gen) changed when both present -> SessionSwitch.
    // 2. Empty -> non-empty or non-empty -> empty -> SessionSwitch.
    // 3. Previously non-empty track list has ZERO surviving exact (hid, gen, guid) matches
    //    (e.g. same-GUID clone switch where every track's handle_gen bumped 20 -> 21!) -> SessionSwitch.
    // 4. Same GUID appears with mutated (hid, gen) across ALL shared GUIDs -> SessionSwitch.
    bool root_changed = (last_session_root_hg_.has_value() && session_root_hg.has_value() &&
                         *last_session_root_hg_ != *session_root_hg);
    bool session_sig_changed = (!last_session_sig_.empty() && !session_signature.empty() &&
                                last_session_sig_ != session_signature);

    size_t surviving_exact = 0;
    for (const auto& k : old_keys) {
        if (new_keys.count(k) > 0) surviving_exact++;
    }

    bool same_guid_gen_shifted_all = false;
    if (!old_keys.empty() && !new_keys.empty() && surviving_exact == 0) {
        same_guid_gen_shifted_all = true;
    }

    bool is_session_switch = root_changed ||
                             session_sig_changed ||
                             (old_keys.empty() != new_keys.empty()) ||
                             same_guid_gen_shifted_all;

    if (exact_same && !root_changed && !session_sig_changed) {
        if (!session_signature.empty()) last_session_sig_ = session_signature;
        current_tracks_ = new_tracks;
        topology_dirty_ = false;
        res.kind = TopologyChangeKind::Unchanged;
        res.new_session_instance_id = id_.session_instance_id;
        res.new_topology_rev = id_.topology_rev;
        for (const auto& [k, _] : active_by_track_) res.retained_tracks.push_back(k);
        return res;
    }

    if (is_session_switch) {
        // P0-1 CRITICAL RULE: NEVER release old-session handles on the new session!
        // Quarantine all old slots immediately and escalate to clean reconnect + our_node_id rotation.
        id_.session_instance_id += 1;
        id_.topology_rev += 1;
        topology_dirty_ = false;
        last_session_root_hg_ = session_root_hg;
        if (!session_signature.empty()) last_session_sig_ = session_signature;
        current_tracks_ = new_tracks;

        for (auto& [_, slot] : active_by_track_) {
            slot.state = PersistentSlotState::QuarantinedStaleSession;
            for (uint32_t sid : {slot.fader_local_slot, slot.solo_local_slot, slot.select_local_slot,
                                 slot.rec_local_slot, slot.input_mon_local_slot}) {
                if (sid != 0) quarantined_by_slot_[sid] = slot;
            }
            res.stale_session_quarantined.push_back(slot);
        }
        active_by_track_.clear();
        active_slot_to_track_.clear();
        invalidate_touches_for_deleted_tracks_locked(true);

        if (!res.stale_session_quarantined.empty()) {
            reconnect_escalation_ = true;
            res.reconnect_required = true;
        }
        res.kind = TopologyChangeKind::SessionSwitch;
        res.new_session_instance_id = id_.session_instance_id;
        res.new_topology_rev = id_.topology_rev;
        metrics_.increment_counter("session_switches_total");
        return res;
    }

    // In-session edit (add / delete / reorder): keep session_instance_id stable, bump topology_rev,
    // RETAIN surviving bindings in place, quarantine ONLY deleted/mutated tracks!
    id_.topology_rev += 1;
    topology_dirty_ = false;
    last_session_root_hg_ = session_root_hg;
    current_tracks_ = new_tracks;

    std::vector<TrackKey> to_remove;
    for (const auto& [tk, slot] : active_by_track_) {
        if (new_keys.count(tk) > 0) {
            res.retained_tracks.push_back(tk);
        } else {
            to_remove.push_back(tk);
        }
    }
    for (const auto& tk : to_remove) {
        auto slot = active_by_track_[tk];
        slot.state = PersistentSlotState::QuarantinedClosing;
        for (uint32_t sid : {slot.fader_local_slot, slot.solo_local_slot, slot.select_local_slot,
                             slot.rec_local_slot, slot.input_mon_local_slot}) {
            if (sid != 0) {
                active_slot_to_track_.erase(sid);
                quarantined_by_slot_[sid] = slot;
            }
        }
        active_by_track_.erase(tk);
        res.slots_to_close_same_session.push_back(slot);
    }

    invalidate_touches_for_deleted_tracks_locked(false);

    res.kind = TopologyChangeKind::InSessionEdit;
    res.new_session_instance_id = id_.session_instance_id;
    res.new_topology_rev = id_.topology_rev;
    metrics_.increment_counter("in_session_topology_edits_total");
    return res;
}

std::optional<PersistentStripSlot> TopologyAndSubscriptionManager::acquire_strip_consumer(
    const TrackKey& track, const std::string& consumer_id,
    bool& need_wire_0014_out, bool& need_wire_006f_on_out) {
    std::lock_guard<std::mutex> lk(mu_);
    need_wire_0014_out = false;
    need_wire_006f_on_out = false;

    if (!is_track_alive_locked(track)) return std::nullopt;

    auto it = active_by_track_.find(track);
    if (it != active_by_track_.end()) {
        auto& slot = it->second;
        bool was_hidden = (slot.state == PersistentSlotState::ActiveHidden || slot.consumers.empty());
        slot.consumers.insert(consumer_id);
        if (was_hidden) {
            slot.state = PersistentSlotState::ActiveVisible;
            need_wire_006f_on_out = true;
        }
        return slot;
    }

    auto proc_base = allocator_.allocate(2, SlotPoolKind::PersistentStrip);
    auto fader_base = allocator_.allocate(2, SlotPoolKind::PersistentStrip);
    auto solo_base = allocator_.allocate(2, SlotPoolKind::PersistentStrip);
    auto sel_base = allocator_.allocate(2, SlotPoolKind::PersistentStrip);
    auto rec_base = allocator_.allocate(2, SlotPoolKind::PersistentStrip);
    auto inmon_base = allocator_.allocate(2, SlotPoolKind::PersistentStrip);
    if (!proc_base || !fader_base || !solo_base || !sel_base || !rec_base || !inmon_base) {
        if (proc_base) allocator_.release(*proc_base, 2, SlotPoolKind::PersistentStrip, true);
        if (fader_base) allocator_.release(*fader_base, 2, SlotPoolKind::PersistentStrip, true);
        if (solo_base) allocator_.release(*solo_base, 2, SlotPoolKind::PersistentStrip, true);
        if (sel_base) allocator_.release(*sel_base, 2, SlotPoolKind::PersistentStrip, true);
        if (rec_base) allocator_.release(*rec_base, 2, SlotPoolKind::PersistentStrip, true);
        if (inmon_base) allocator_.release(*inmon_base, 2, SlotPoolKind::PersistentStrip, true);
        return std::nullopt;
    }

    PersistentStripSlot slot;
    slot.track = track;
    slot.conn_epoch = id_.conn_epoch;
    slot.session_instance_id = id_.session_instance_id;
    slot.slot_gen = next_slot_gen_++;
    slot.local_proc_id = *proc_base;
    slot.local_proc_gen = 1;
    slot.fader_local_slot = *fader_base;
    slot.solo_local_slot = *solo_base;
    slot.select_local_slot = *sel_base;
    slot.rec_local_slot = *rec_base;
    slot.input_mon_local_slot = *inmon_base;
    slot.state = PersistentSlotState::ActiveVisible;
    slot.consumers.insert(consumer_id);

    active_by_track_[track] = slot;
    active_slot_to_track_[slot.fader_local_slot] = {track, StripSlotKind::Fader};
    active_slot_to_track_[slot.solo_local_slot] = {track, StripSlotKind::Solo};
    active_slot_to_track_[slot.select_local_slot] = {track, StripSlotKind::Select};
    active_slot_to_track_[slot.rec_local_slot] = {track, StripSlotKind::RecordLed};
    active_slot_to_track_[slot.input_mon_local_slot] = {track, StripSlotKind::InputMonitor};
    need_wire_0014_out = true;
    need_wire_006f_on_out = true;
    return slot;
}

bool TopologyAndSubscriptionManager::release_strip_consumer(
    const TrackKey& track, const std::string& consumer_id,
    uint32_t& local_proc_id_out, bool& need_wire_006f_off_out) {
    std::lock_guard<std::mutex> lk(mu_);
    local_proc_id_out = 0;
    need_wire_006f_off_out = false;

    auto it = active_by_track_.find(track);
    if (it == active_by_track_.end()) return false;
    auto& slot = it->second;
    slot.consumers.erase(consumer_id);
    local_proc_id_out = slot.local_proc_id;
    if (slot.consumers.empty() && slot.state == PersistentSlotState::ActiveVisible) {
        slot.state = PersistentSlotState::ActiveHidden;
        need_wire_006f_off_out = true;
    }
    return true;
}

void TopologyAndSubscriptionManager::confirm_quarantined_slot_closed(uint32_t fader_slot, bool off_ok) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = quarantined_by_slot_.find(fader_slot);
    if (it == quarantined_by_slot_.end()) return;
    auto& slot = it->second;
    if (!off_ok) {
        allocator_.release(slot.local_proc_id, 2, SlotPoolKind::PersistentStrip, false);
        for (uint32_t sid : {slot.fader_local_slot, slot.solo_local_slot, slot.select_local_slot,
                             slot.rec_local_slot, slot.input_mon_local_slot}) {
            if (sid != 0) allocator_.release(sid, 2, SlotPoolKind::PersistentStrip, false);
        }
        reconnect_escalation_ = true;
        metrics_.increment_counter("quarantined_close_failed_escalations");
        return;
    }
    for (uint32_t sid : {slot.fader_local_slot, slot.solo_local_slot, slot.select_local_slot,
                         slot.rec_local_slot, slot.input_mon_local_slot}) {
        auto qit = quarantined_by_slot_.find(sid);
        if (qit != quarantined_by_slot_.end()) qit->second.state = PersistentSlotState::Closed;
    }
}

void TopologyAndSubscriptionManager::register_known_meter_slot(uint32_t local_slot) {
    std::lock_guard<std::mutex> lk(mu_);
    if (local_slot != 0) known_meter_slots_.insert(local_slot);
}

void TopologyAndSubscriptionManager::register_known_aux_range(uint32_t base_slot, uint32_t count) {
    std::lock_guard<std::mutex> lk(mu_);
    for (uint32_t i = 0; i < count; ++i) {
        if (base_slot + i != 0) known_meter_slots_.insert(base_slot + i);
    }
}

CallbackDispatchDecision TopologyAndSubscriptionManager::evaluate_inbound_slot_callback(uint32_t slot) {
    std::lock_guard<std::mutex> lk(mu_);
    CallbackDispatchDecision d;

    if (known_meter_slots_.count(slot) > 0) {
        d.forward_to_bridge = false;
        d.reconnect_required = false;
        d.reason = "known_meter_slot_ignored";
        return d;
    }

    auto ait = active_slot_to_track_.find(slot);
    if (ait != active_slot_to_track_.end()) {
        auto tit = active_by_track_.find(ait->second.first);
        if (tit != active_by_track_.end()) {
            const auto& ps = tit->second;
            bool visible = (ps.state == PersistentSlotState::ActiveVisible);
            d.track = ps.track;
            d.slot_kind = ait->second.second;
            d.slot_gen = ps.slot_gen;
            d.forward_to_bridge = visible;
            d.reason = visible ? "active_visible" : "active_hidden_suppressed";
            metrics_.record_slot_rx(slot, ps.slot_gen, false, visible);
            return d;
        }
    }

    auto qit = quarantined_by_slot_.find(slot);
    if (qit != quarantined_by_slot_.end()) {
        const auto& qs = qit->second;
        d.forward_to_bridge = false;  // P0-1 HARD INVARIANT: quarantined slots NEVER forward!
        d.slot_gen = qs.slot_gen;
        metrics_.record_slot_rx(slot, qs.slot_gen, true, false);
        if (qs.state == PersistentSlotState::Closed || qs.state == PersistentSlotState::QuarantinedStaleSession) {
            reconnect_escalation_ = true;
            d.reconnect_required = true;
            d.reason = "unexpected_callback_on_closed_or_stale_slot";
            metrics_.increment_counter("reconnect_escalations_unexpected_slot_rx");
        } else {
            d.reason = "quarantined_closing_muted";
        }
        return d;
    }

    // Unknown slot callback — cannot confirm ownership -> mute and escalate reconnect!
    metrics_.record_unknown_slot_rx(slot);
    reconnect_escalation_ = true;
    d.forward_to_bridge = false;
    d.reconnect_required = true;
    d.reason = "unknown_slot_escalate_reconnect";
    return d;
}

TokenCheckResult TopologyAndSubscriptionManager::validate_token(const OperationToken& token) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!token.client_id.empty() && token.client_id != id_.client_id) {
        return {false, "client_id_mismatch"};
    }
    if (token.conn_epoch == 0 || token.conn_epoch != id_.conn_epoch) {
        return {false, "conn_epoch_mismatch"};
    }
    if (token.session_instance_id == 0 || token.session_instance_id != id_.session_instance_id) {
        return {false, "session_instance_mismatch"};
    }
    if (topology_dirty_) {
        return {false, "topology_dirty_pending_reconcile"};
    }
    if (token.require_exact_topology_rev && token.topology_rev != id_.topology_rev) {
        return {false, "topology_rev_changed"};
    }
    if (token.track.handle_id != 0 && !is_track_alive_locked(token.track)) {
        return {false, "track_handle_no_longer_alive"};
    }
    return {true, ""};
}

OperationToken TopologyAndSubscriptionManager::issue_token(
    const TrackKey& track, uint32_t target_hid, uint32_t target_gen,
    uint32_t control_slot, bool require_exact_topology_rev) const {
    std::lock_guard<std::mutex> lk(mu_);
    OperationToken tok;
    tok.client_id = id_.client_id;
    tok.conn_epoch = id_.conn_epoch;
    tok.session_instance_id = id_.session_instance_id;
    tok.topology_rev = id_.topology_rev;
    tok.require_exact_topology_rev = require_exact_topology_rev;
    tok.track = track;
    tok.target_hid = target_hid;
    tok.target_gen = target_gen;
    tok.control_slot = control_slot;
    return tok;
}

bool TopologyAndSubscriptionManager::begin_touch(
    const std::string& device_id, uint64_t gesture_id, const TrackKey& track,
    bool capacitive, int64_t now_ms, TouchLease& out_lease) {
    std::lock_guard<std::mutex> lk(mu_);
    if (topology_dirty_ || !is_track_alive_locked(track)) return false;

    auto it = active_touches_.find(track);
    if (it != active_touches_.end() && it->second.active && it->second.owner_device_id != device_id) {
        return false;  // Another device currently owns this fader gesture!
    }

    TouchLease lease;
    lease.owner_device_id = device_id;
    lease.gesture_id = gesture_id;
    lease.capacitive = capacitive;
    lease.last_activity_ms = now_ms;
    lease.active = true;
    lease.token.client_id = id_.client_id;
    lease.token.conn_epoch = id_.conn_epoch;
    lease.token.session_instance_id = id_.session_instance_id;
    lease.token.topology_rev = id_.topology_rev;
    lease.token.track = track;

    active_touches_[track] = lease;
    out_lease = lease;
    return true;
}

bool TopologyAndSubscriptionManager::has_active_touch_by(
    const std::string& device_id, const TrackKey& track) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = active_touches_.find(track);
    return it != active_touches_.end() && it->second.active && it->second.owner_device_id == device_id;
}

void TopologyAndSubscriptionManager::refresh_touch_activity(
    const std::string& device_id, const TrackKey& track, int64_t now_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = active_touches_.find(track);
    if (it != active_touches_.end() && it->second.active && it->second.owner_device_id == device_id) {
        it->second.last_activity_ms = now_ms;
    }
}

bool TopologyAndSubscriptionManager::can_device_write_fader(
    const std::string& device_id, const TrackKey& track, uint64_t gesture_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (topology_dirty_ || !is_track_alive_locked(track)) return false;
    auto it = active_touches_.find(track);
    if (it == active_touches_.end() || !it->second.active) return true;
    if (it->second.owner_device_id != device_id) return false;
    if (gesture_id != 0 && it->second.gesture_id != gesture_id) return false;
    return true;
}

TouchReleaseDecision TopologyAndSubscriptionManager::end_touch(
    const std::string& device_id, uint64_t gesture_id, const TrackKey& track) {
    std::lock_guard<std::mutex> lk(mu_);
    TouchReleaseDecision dec;
    auto it = active_touches_.find(track);
    if (it == active_touches_.end() || !it->second.active) {
        dec.reason = "no_active_touch";
        return dec;
    }
    if (it->second.owner_device_id != device_id ||
        (gesture_id != 0 && it->second.gesture_id != gesture_id)) {
        dec.reason = "not_touch_owner";
        return dec;
    }
    auto lease = it->second;
    active_touches_.erase(it);
    dec.token = lease.token;

    if (lease.token.conn_epoch != id_.conn_epoch ||
        lease.token.session_instance_id != id_.session_instance_id) {
        dec.send_wire_touch_off = false;
        dec.host_reconcile_needed = true;
        dec.reason = "touch_aborted_session_or_epoch_changed";
        return dec;
    }
    if (!is_track_alive_locked(track)) {
        dec.send_wire_touch_off = false;
        dec.host_reconcile_needed = true;
        dec.reason = "touch_aborted_track_deleted";
        return dec;
    }
    dec.send_wire_touch_off = true;
    dec.reason = "normal_owner_release";
    return dec;
}

std::vector<TouchReleaseDecision> TopologyAndSubscriptionManager::expire_non_capacitive_touches(
    int64_t now_ms, int64_t timeout_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<TouchReleaseDecision> out;
    if (timeout_ms <= 0) return out;
    for (auto it = active_touches_.begin(); it != active_touches_.end(); ) {
        const auto& lease = it->second;
        if (!lease.capacitive && (now_ms - lease.last_activity_ms) >= timeout_ms) {
            TouchReleaseDecision dec;
            dec.token = lease.token;
            bool still_valid = (lease.token.conn_epoch == id_.conn_epoch &&
                                lease.token.session_instance_id == id_.session_instance_id &&
                                is_track_alive_locked(lease.token.track));
            dec.send_wire_touch_off = still_valid;
            dec.host_reconcile_needed = !still_valid;
            dec.reason = "non_capacitive_timeout_release";
            out.push_back(std::move(dec));
            it = active_touches_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

std::vector<TouchReleaseDecision> TopologyAndSubscriptionManager::handle_device_disconnected(
    const std::string& device_id) {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<TouchReleaseDecision> out;
    for (auto it = active_touches_.begin(); it != active_touches_.end(); ) {
        if (it->second.owner_device_id == device_id) {
            TouchReleaseDecision dec;
            dec.token = it->second.token;
            bool still_valid = (dec.token.conn_epoch == id_.conn_epoch &&
                                dec.token.session_instance_id == id_.session_instance_id &&
                                is_track_alive_locked(dec.token.track));
            dec.send_wire_touch_off = still_valid;
            dec.host_reconcile_needed = !still_valid;
            dec.reason = "device_disconnected_release";
            out.push_back(std::move(dec));
            it = active_touches_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

std::vector<TouchReleaseDecision> TopologyAndSubscriptionManager::handle_host_disconnected() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<TouchReleaseDecision> out;
    for (auto& [_, lease] : active_touches_) {
        TouchReleaseDecision dec;
        dec.token = lease.token;
        dec.send_wire_touch_off = false;
        // Codex M0 Decision 3: Do NOT blindly assume Pro Tools cleared host touch on disconnect — mark reconcile!
        dec.host_reconcile_needed = true;
        dec.reason = "host_disconnected_requires_touch_reconcile";
        out.push_back(std::move(dec));
    }
    active_touches_.clear();
    return out;
}

IdentitySnapshot TopologyAndSubscriptionManager::identity() const {
    std::lock_guard<std::mutex> lk(mu_);
    return id_;
}

std::vector<TrackSnapshot> TopologyAndSubscriptionManager::tracks_snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_tracks_;
}

std::optional<TrackSnapshot> TopologyAndSubscriptionManager::find_track_by_key(const TrackKey& key) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& t : current_tracks_) {
        if (t.key == key) return t;
    }
    return std::nullopt;
}

void TopologyAndSubscriptionManager::update_track_live_fader(const TrackKey& key, float norm, const std::string& text) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& t : current_tracks_) {
        if (t.key == key) {
            t.fader_norm = norm;
            t.fader_text = text;
            break;
        }
    }
}

void TopologyAndSubscriptionManager::update_track_live_switch(const TrackKey& key, const std::string& sw_name, bool on) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& t : current_tracks_) {
        if (t.key == key) {
            if (sw_name == "mute") t.mute = on;
            else if (sw_name == "solo") t.solo = on;
            else if (sw_name == "select") t.selected = on;
            else if (sw_name == "rec") t.rec_arm = on;
            else if (sw_name == "input_mon") t.input_monitor = on;
            break;
        }
    }
}

void TopologyAndSubscriptionManager::update_track_live_auto_mode(const TrackKey& key, const std::string& mode_label) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& t : current_tracks_) {
        if (t.key == key) {
            t.automation_mode = mode_label;
            break;
        }
    }
}

std::optional<TrackKey> TopologyAndSubscriptionManager::update_track_live_color(
    uint32_t track_hid, const std::string& color_hex) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& t : current_tracks_) {
        if (t.key.handle_id == track_hid) {
            t.color_hex = color_hex;
            return t.key;
        }
    }
    return std::nullopt;
}

size_t TopologyAndSubscriptionManager::active_slot_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_by_track_.size();
}

std::vector<PersistentStripSlot> TopologyAndSubscriptionManager::active_slots_snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<PersistentStripSlot> out;
    out.reserve(active_by_track_.size());
    for (const auto& [_, slot] : active_by_track_) {
        out.push_back(slot);
    }
    return out;
}

size_t TopologyAndSubscriptionManager::quarantined_slot_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return quarantined_by_slot_.size();
}

size_t TopologyAndSubscriptionManager::active_touch_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_touches_.size();
}

bool TopologyAndSubscriptionManager::reconnect_escalation_pending() const {
    std::lock_guard<std::mutex> lk(mu_);
    return reconnect_escalation_;
}

bool TopologyAndSubscriptionManager::is_track_alive_locked(const TrackKey& key) const {
    for (const auto& t : current_tracks_) {
        if (t.key == key) return true;
    }
    return false;
}

void TopologyAndSubscriptionManager::invalidate_touches_for_deleted_tracks_locked(bool is_session_switch) {
    for (auto it = active_touches_.begin(); it != active_touches_.end(); ) {
        if (is_session_switch || !is_track_alive_locked(it->first)) {
            metrics_.increment_counter("touches_aborted_on_topology_change");
            it = active_touches_.erase(it);
        } else {
            ++it;
        }
    }
}

}  // namespace opendof::core
