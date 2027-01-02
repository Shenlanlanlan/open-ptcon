#include "bridge/surface_bridge.hpp"

#include <algorithm>
#include <chrono>
#include <set>

namespace opendof::bridge {

void DropOldEgressBuffer::push_continuous(const std::string& slot_key, BridgeAction action) {
    std::lock_guard<std::mutex> lk(mu_);
    if (continuous_latest_.count(slot_key) > 0) {
        dropped_overwritten_ += 1;
    }
    continuous_latest_[slot_key] = std::move(action);
}

void DropOldEgressBuffer::push_reliable(BridgeAction action) {
    std::lock_guard<std::mutex> lk(mu_);
    if (reliable_queue_.size() > 1024) {
        reliable_queue_.erase(reliable_queue_.begin());
        dropped_overwritten_ += 1;
    }
    reliable_queue_.push_back(std::move(action));
}

std::vector<BridgeAction> DropOldEgressBuffer::drain(size_t max_items) {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<BridgeAction> out;
    out.reserve(std::min(max_items, reliable_queue_.size() + continuous_latest_.size()));
    while (!reliable_queue_.empty() && out.size() < max_items) {
        out.push_back(std::move(reliable_queue_.front()));
        reliable_queue_.erase(reliable_queue_.begin());
    }
    for (auto it = continuous_latest_.begin(); it != continuous_latest_.end() && out.size() < max_items; ) {
        out.push_back(std::move(it->second));
        it = continuous_latest_.erase(it);
    }
    return out;
}

uint64_t DropOldEgressBuffer::dropped_overwritten_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return dropped_overwritten_;
}

SurfaceBridge::SurfaceBridge(core::ICoreEngine& engine) : engine_(engine) {
    engine_.set_feedback_callback([this](const core::HostFeedbackEvent& ev) { on_host_feedback(ev); });
}

void SurfaceBridge::set_devices_changed_callback(DevicesChangedCb cb) {
    std::lock_guard<std::mutex> lk(mu_);
    devices_changed_cb_ = std::move(cb);
}

void SurfaceBridge::set_global_event_callback(GlobalEventCb cb) {
    std::lock_guard<std::mutex> lk(mu_);
    global_event_cb_ = std::move(cb);
}

void SurfaceBridge::notify_devices_changed(size_t count) {
    DevicesChangedCb cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = devices_changed_cb_;
    }
    if (cb) cb(count);
}

void SurfaceBridge::emit_global_event(const BridgeAction& act) {
    GlobalEventCb cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = global_event_cb_;
    }
    if (cb) cb(act);
}

void SurfaceBridge::register_device(const DeviceViewConfig& cfg, DeviceSendFn send_fn) {
    std::vector<std::string> to_snapshot;
    size_t cnt = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto& slot = devices_[cfg.device_id];
        slot.cfg = cfg;
        // Restore persisted view settings if this named console previously reconnected/navigated!
        if (auto sit = saved_configs_.find(cfg.device_id); sit != saved_configs_.end()) {
            const auto& saved = sit->second;
            slot.cfg.profile_id = saved.profile_id;
            slot.cfg.follow_mode = saved.follow_mode;
            slot.cfg.bank_group = saved.bank_group;
            slot.cfg.group_order = saved.group_order;
            slot.cfg.s1_track_offset = saved.s1_track_offset;
            slot.cfg.bank_size = saved.bank_size;
            slot.cfg.bank_offset = saved.bank_offset;
            slot.cfg.bank_link_pt = saved.bank_link_pt;
            slot.cfg.meter_min_interval_ms = saved.meter_min_interval_ms;
        }
        if (slot.cfg.profile_id.empty()) slot.cfg.profile_id = "default_osc";
        if (slot.cfg.bank_group.empty()) slot.cfg.bank_group = "main";
        slot.send_fn = std::move(send_fn);
        if (slot.cfg.follow_mode == DeviceFollowMode::LinkedBank) {
            to_snapshot = apply_linked_group_layout_locked(slot.cfg.bank_group, slot.cfg.bank_offset);
        } else if (slot.cfg.follow_mode == DeviceFollowMode::LinkS1) {
            to_snapshot = apply_link_s1_layout_locked(last_s1_leftmost_idx_);
        } else {
            sync_device_upstream_subscriptions_locked(slot);
            to_snapshot.push_back(cfg.device_id);
        }
        cnt = devices_.size();
    }
    for (const auto& id : to_snapshot) send_full_snapshot(id);
    notify_devices_changed(cnt);
}

void SurfaceBridge::unregister_device(const std::string& device_id) {
    std::vector<core::TrackKey> to_release;
    std::vector<std::string> to_snapshot;
    size_t cnt = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = devices_.find(device_id);
        if (it == devices_.end()) return;
        const bool was_linked = (it->second.cfg.follow_mode == DeviceFollowMode::LinkedBank);
        const std::string group = it->second.cfg.bank_group;
        to_release = it->second.current_strip_tracks;
        devices_.erase(it);
        if (was_linked && !group.empty()) {
            // Re-pack remaining LinkedBank members cleanly from the first remaining member's offset
            uint32_t base = 0;
            bool found = false;
            for (const auto& [_, d] : devices_) {
                if (d.cfg.follow_mode == DeviceFollowMode::LinkedBank && d.cfg.bank_group == group) {
                    if (!found || d.cfg.bank_offset < base) { base = d.cfg.bank_offset; found = true; }
                }
            }
            if (found) to_snapshot = apply_linked_group_layout_locked(group, base);
        }
        cnt = devices_.size();
    }
    engine_.on_device_disconnected(device_id);
    for (const auto& tk : to_release) {
        engine_.release_strip(tk, device_id);
    }
    for (const auto& id : to_snapshot) send_full_snapshot(id);
    notify_devices_changed(cnt);
}

void SurfaceBridge::sync_device_upstream_subscriptions_locked(DeviceSlot& dev, bool allow_bank_clamp) {
    auto tracks = engine_.tracks();
    std::vector<core::TrackKey> desired;
    const uint32_t total = static_cast<uint32_t>(tracks.size());
    if (allow_bank_clamp && dev.cfg.bank_offset >= total && total > 0) {
        dev.cfg.bank_offset = ((total - 1) / std::max<uint32_t>(1, dev.cfg.bank_size)) * dev.cfg.bank_size;
    }
    for (uint32_t i = 0; i < dev.cfg.bank_size; ++i) {
        uint32_t idx = dev.cfg.bank_offset + i;
        if (idx < total) desired.push_back(tracks[idx].key);
    }

    // Keep any gesture-locked tracks subscribed until touch finishes!
    std::set<core::TrackKey> desired_set(desired.begin(), desired.end());
    for (const auto& [_, locked_tk] : dev.gesture_locked_tracks) {
        desired_set.insert(locked_tk);
    }
    std::set<core::TrackKey> old_set(dev.current_strip_tracks.begin(), dev.current_strip_tracks.end());

    // Release old tracks FIRST so Pro Tools frees active 0x0087 meter slots BEFORE new bank tracks subscribe!
    for (const auto& tk : old_set) {
        if (desired_set.count(tk) == 0) engine_.release_strip(tk, dev.cfg.device_id);
    }
    for (const auto& tk : desired_set) {
        if (old_set.count(tk) == 0) engine_.acquire_strip(tk, dev.cfg.device_id);
    }
    dev.current_strip_tracks.assign(desired_set.begin(), desired_set.end());

    if (dev.cfg.bank_link_pt && dev.cfg.follow_mode != DeviceFollowMode::LinkedBank &&
        dev.cfg.follow_mode != DeviceFollowMode::LinkS1 && !desired.empty()) {
        engine_.notify_bank_leftmost(desired.front(), dev.cfg.bank_size);
    }
}

std::vector<std::string> SurfaceBridge::apply_link_s1_layout_locked(int32_t s1_leftmost_idx) {
    last_s1_leftmost_idx_ = std::max(0, s1_leftmost_idx);
    auto tracks = engine_.tracks();
    const int32_t total = static_cast<int32_t>(tracks.size());
    std::vector<std::string> affected;
    for (auto& [dev_id, dev] : devices_) {
        if (dev.cfg.follow_mode != DeviceFollowMode::LinkS1) continue;
        if (!dev.gesture_locked_tracks.empty()) continue;
        int32_t desired = last_s1_leftmost_idx_ + dev.cfg.s1_track_offset;
        if (desired < 0) desired = 0;
        if (total > 0 && desired >= total) desired = total - 1;
        dev.cfg.bank_offset = static_cast<uint32_t>(desired);
        dev.cfg.device_view_rev += 1;
        sync_device_upstream_subscriptions_locked(dev, false);
        affected.push_back(dev_id);
    }
    return affected;
}

std::vector<std::string> SurfaceBridge::apply_linked_group_layout_locked(const std::string& group, uint32_t base_offset) {
    std::vector<DeviceSlot*> members;
    for (auto& [_, dev] : devices_) {
        if (dev.cfg.follow_mode == DeviceFollowMode::LinkedBank && dev.cfg.bank_group == group) {
            members.push_back(&dev);
        }
    }
    std::sort(members.begin(), members.end(), [](const DeviceSlot* a, const DeviceSlot* b) {
        if (a->cfg.group_order != b->cfg.group_order) return a->cfg.group_order < b->cfg.group_order;
        return a->cfg.device_id < b->cfg.device_id;
    });

    auto tracks = engine_.tracks();
    const uint32_t total = static_cast<uint32_t>(tracks.size());
    uint32_t group_width = 0;
    bool any_link_pt = false;
    for (auto* m : members) {
        group_width += std::max<uint32_t>(1, m->cfg.bank_size);
        if (m->cfg.bank_link_pt) any_link_pt = true;
    }
    if (total > 0 && base_offset >= total) {
        uint32_t step = std::max<uint32_t>(1, group_width);
        base_offset = ((total - 1) / step) * step;
    }

    std::vector<std::string> affected;
    uint32_t cursor = base_offset;
    for (auto* m : members) {
        m->cfg.bank_offset = cursor;
        m->cfg.device_view_rev += 1;
        sync_device_upstream_subscriptions_locked(*m, false);
        affected.push_back(m->cfg.device_id);
        cursor += std::max<uint32_t>(1, m->cfg.bank_size);
    }
    if (any_link_pt && base_offset < total && group_width > 0) {
        engine_.notify_bank_leftmost(tracks[base_offset].key, group_width);
    }
    return affected;
}

std::vector<std::string> SurfaceBridge::sync_follow_selected_devices_locked(uint32_t target_track_idx) {
    std::vector<std::string> moved;
    for (auto& [dev_id, dev] : devices_) {
        if (dev.cfg.follow_mode != DeviceFollowMode::FollowSelected) continue;
        if (!dev.gesture_locked_tracks.empty()) continue;
        uint32_t step = std::max<uint32_t>(1, dev.cfg.bank_size);
        if (target_track_idx < dev.cfg.bank_offset || target_track_idx >= dev.cfg.bank_offset + step) {
            dev.cfg.bank_offset = (target_track_idx / step) * step;
            dev.cfg.device_view_rev += 1;
            sync_device_upstream_subscriptions_locked(dev);
            moved.push_back(dev_id);
        }
    }
    return moved;
}

std::optional<core::TrackKey> SurfaceBridge::resolve_target_locked(DeviceSlot& dev, const BridgeAction& action) {
    // If inside an active gesture, ALWAYS bind to the gesture's original locked TrackKey!
    if (action.gesture_id != 0) {
        auto git = dev.gesture_locked_tracks.find(action.gesture_id);
        if (git != dev.gesture_locked_tracks.end()) {
            return git->second;
        }
    }
    if (action.target_mode == TargetMode::TrackUid || action.target_mode == TargetMode::LockedTrack) {
        return action.locked_track;
    }
    auto tracks = engine_.tracks();
    if (action.target_mode == TargetMode::SelectedTrack) {
        if (selected_track_.has_value()) return *selected_track_;
        for (const auto& t : tracks) {
            if (t.selected) return t.key;
        }
        if (!tracks.empty()) return tracks.front().key;
        return std::nullopt;
    }
    if (action.target_mode == TargetMode::AttentionTrack) {
        if (attention_track_.has_value()) return *attention_track_;
        if (selected_track_.has_value()) return *selected_track_;
        if (!tracks.empty()) return tracks.front().key;
        return std::nullopt;
    }
    if (action.target_mode == TargetMode::BankSlot) {
        uint32_t idx = dev.cfg.bank_offset + action.bank_slot_index;
        if (idx < tracks.size()) return tracks[idx].key;
    }
    return std::nullopt;
}

bool SurfaceBridge::handle_device_action(const BridgeAction& action) {
    if (action.source != ActionSource::DeviceInput) return false;

    if (action.param == ControlParam::RequestSync) {
        // Push already-cached live snapshot IMMEDIATELY (<0.1ms) so hardware LCDs/faders respond instantaneously!
        send_full_snapshot(action.device_id);
        // Optional deep 0x002F refresh (skipped when int_val == 1 fast-snapshot mode)
        if (action.int_val != 1) {
            std::vector<core::TrackKey> visible_tracks;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = devices_.find(action.device_id);
                if (it != devices_.end()) {
                    auto trks = engine_.tracks();
                    for (uint32_t i = 0; i < it->second.cfg.bank_size; ++i) {
                        uint32_t idx = it->second.cfg.bank_offset + i;
                        if (idx < trks.size()) visible_tracks.push_back(trks[idx].key);
                    }
                }
            }
            for (const auto& tk : visible_tracks) {
                engine_.refresh_strip_values(tk);
            }
            if (!visible_tracks.empty()) {
                send_full_snapshot(action.device_id);
            }
        }
        return true;
    }

    if (action.param == ControlParam::BankLinkPt) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = devices_.find(action.device_id);
            if (it == devices_.end()) return false;
            it->second.cfg.bank_link_pt = action.bool_val;
            if (action.bool_val) {
                sync_device_upstream_subscriptions_locked(it->second);
            }
        }
        send_full_snapshot(action.device_id);
        return true;
    }

    if (action.param == ControlParam::BankPrev || action.param == ControlParam::BankNext ||
        action.param == ControlParam::NudgePrev || action.param == ControlParam::NudgeNext ||
        action.param == ControlParam::BankOffset) {
        std::vector<std::string> affected;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = devices_.find(action.device_id);
            if (it == devices_.end()) return false;
            auto& dev = it->second;
            auto tracks = engine_.tracks();
            const uint32_t total = static_cast<uint32_t>(tracks.size());

            auto compute_next_offset = [&](uint32_t cur, uint32_t bank_step) -> uint32_t {
                if (action.param == ControlParam::BankPrev) {
                    return (cur >= bank_step) ? (cur - bank_step) : 0;
                }
                if (action.param == ControlParam::BankNext) {
                    return (cur + bank_step < total) ? (cur + bank_step) : cur;
                }
                if (action.param == ControlParam::NudgePrev) {
                    return (cur > 0) ? (cur - 1) : 0;
                }
                if (action.param == ControlParam::NudgeNext) {
                    return (cur + 1 < total) ? (cur + 1) : cur;
                }
                return std::min<uint32_t>(static_cast<uint32_t>(std::max(0, action.int_val)),
                                          total > 0 ? total - 1 : 0);
            };

            if (dev.cfg.follow_mode == DeviceFollowMode::LinkS1) {
                uint32_t step = std::max<uint32_t>(1, dev.cfg.bank_size);
                uint32_t next_s1 = compute_next_offset(static_cast<uint32_t>(std::max(0, last_s1_leftmost_idx_)), step);
                affected = apply_link_s1_layout_locked(static_cast<int32_t>(next_s1));
                if (next_s1 < total) {
                    // Only sends 0x71 if coexistence_mode is CoexistLinkS1 or Standalone!
                    engine_.notify_bank_leftmost(tracks[next_s1].key, dev.cfg.bank_size);
                }
            } else if (dev.cfg.follow_mode == DeviceFollowMode::LinkedBank && !dev.cfg.bank_group.empty()) {
                // LinkedBank (连体并机): Bank shifts by combined group width; Nudge shifts by 1 track!
                uint32_t base_offset = dev.cfg.bank_offset;
                uint32_t group_width = 0;
                bool first = true;
                for (const auto& [_, m] : devices_) {
                    if (m.cfg.follow_mode == DeviceFollowMode::LinkedBank && m.cfg.bank_group == dev.cfg.bank_group) {
                        if (first || m.cfg.bank_offset < base_offset) {
                            base_offset = m.cfg.bank_offset;
                            first = false;
                        }
                        group_width += std::max<uint32_t>(1, m.cfg.bank_size);
                    }
                }
                base_offset = compute_next_offset(base_offset, std::max<uint32_t>(1, group_width));
                affected = apply_linked_group_layout_locked(dev.cfg.bank_group, base_offset);
            } else if (dev.cfg.follow_mode == DeviceFollowMode::Mirror && !dev.cfg.bank_group.empty()) {
                const uint32_t step = std::max<uint32_t>(1, dev.cfg.bank_size);
                uint32_t next_off = compute_next_offset(dev.cfg.bank_offset, step);
                for (auto& [mid, m] : devices_) {
                    if (m.cfg.follow_mode == DeviceFollowMode::Mirror && m.cfg.bank_group == dev.cfg.bank_group) {
                        m.cfg.bank_offset = next_off;
                        m.cfg.device_view_rev += 1;
                        sync_device_upstream_subscriptions_locked(m);
                        affected.push_back(mid);
                    }
                }
            } else {
                const uint32_t step = std::max<uint32_t>(1, dev.cfg.bank_size);
                dev.cfg.bank_offset = compute_next_offset(dev.cfg.bank_offset, step);
                dev.cfg.device_view_rev += 1;
                sync_device_upstream_subscriptions_locked(dev);
                affected.push_back(action.device_id);
            }
        }
        for (const auto& id : affected) send_full_snapshot(id);
        notify_devices_changed(device_count());
        return true;
    }

    if (action.param == ControlParam::TransportPlay) return engine_.set_transport(action.device_id, "play", action.bool_val);
    if (action.param == ControlParam::TransportStop) return engine_.set_transport(action.device_id, "stop", action.bool_val);
    if (action.param == ControlParam::TransportRecord) return engine_.set_transport(action.device_id, "record", action.bool_val);
    if (action.param == ControlParam::TransportLoop) return engine_.set_transport(action.device_id, "loop", action.bool_val);
    if (action.param == ControlParam::GlobalCommand) return engine_.execute_command(action.text_val).ok;
    if (action.param == ControlParam::SetAttention && action.target_mode == TargetMode::BridgeSystem && !action.bool_val) {
        return engine_.clear_attention_track();
    }

    std::optional<core::TrackKey> target;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = devices_.find(action.device_id);
        if (it == devices_.end()) return false;
        target = resolve_target_locked(it->second, action);
        if (!target.has_value()) return false;
        if (action.param == ControlParam::FaderTouch && action.gesture_id != 0) {
            if (action.bool_val) {
                it->second.gesture_locked_tracks[action.gesture_id] = *target;
                sync_device_upstream_subscriptions_locked(it->second);
            } else {
                it->second.gesture_locked_tracks.erase(action.gesture_id);
                sync_device_upstream_subscriptions_locked(it->second);
            }
        }
    }

    switch (action.param) {
        case ControlParam::FaderTouch:
            if (action.bool_val) {
                return engine_.begin_fader_touch(action.device_id, action.gesture_id, *target, action.capacitive_touch);
            } else {
                return engine_.end_fader_touch(action.device_id, action.gesture_id, *target);
            }
        case ControlParam::Fader: {
            float v = action.axes.empty() ? 0.0f : action.axes[0].value;
            return engine_.set_fader_norm(action.device_id, action.gesture_id, *target, v);
        }
        case ControlParam::Pan: {
            float v = action.axes.empty() ? 0.0f : action.axes[0].value;
            return engine_.set_pan_norm(action.device_id, action.gesture_id, *target, v);
        }
        case ControlParam::Pan3D: {
            float x = 0.0f, y = 0.0f, z = 0.0f;
            for (const auto& ax : action.axes) {
                if (ax.axis == "x") x = ax.value;
                else if (ax.axis == "y") y = ax.value;
                else if (ax.axis == "z") z = ax.value;
            }
            return engine_.set_pan_3d(action.device_id, action.gesture_id, *target, x, y, z);
        }
        case ControlParam::Mute:
            return engine_.set_track_switch(action.device_id, *target, "mute", action.bool_val,
                                            action.op_kind == ActionOpKind::Toggle);
        case ControlParam::Solo:
            return engine_.set_track_switch(action.device_id, *target, "solo", action.bool_val,
                                            action.op_kind == ActionOpKind::Toggle);
        case ControlParam::Select: {
            std::vector<std::string> follow_moved;
            if (action.bool_val) {
                auto trks = engine_.tracks();
                int sel_idx = -1;
                for (size_t i = 0; i < trks.size(); ++i) {
                    if (trks[i].key == *target) { sel_idx = static_cast<int>(i); break; }
                }
                std::lock_guard<std::mutex> lk(mu_);
                selected_track_ = *target;
                if (sel_idx >= 0) {
                    follow_moved = sync_follow_selected_devices_locked(static_cast<uint32_t>(sel_idx));
                }
            }
            bool ok = engine_.set_track_switch(action.device_id, *target, "select", action.bool_val,
                                               action.op_kind == ActionOpKind::Toggle);
            for (const auto& id : follow_moved) send_full_snapshot(id);
            return ok;
        }
        case ControlParam::RecordArm:
            return engine_.set_track_switch(action.device_id, *target, "rec", action.bool_val,
                                            action.op_kind == ActionOpKind::Toggle);
        case ControlParam::InputMonitor:
            return engine_.set_track_switch(action.device_id, *target, "input_mon", action.bool_val,
                                            action.op_kind == ActionOpKind::Toggle);
        case ControlParam::SetAttention:
            return action.bool_val ? engine_.set_attention_track(*target) : engine_.clear_attention_track();
        case ControlParam::AutomationMode: {
            std::string m = !action.text_val.empty() ? action.text_val : std::to_string(action.int_val);
            return engine_.set_automation_mode(*target, m).ok;
        }
        case ControlParam::PluginBypass:
            return engine_.toggle_plugin_bypass(*target, action.sub_slot_index).ok;
        case ControlParam::PluginWindow:
            return engine_.set_plugin_window(*target, action.sub_slot_index, action.bool_val).ok;
        case ControlParam::PluginParamDelta:
            return engine_.set_plugin_param_delta(*target, action.sub_slot_index, action.text_val, action.int_val).ok;
        case ControlParam::SendLevelDelta:
            return engine_.set_send_level_delta(*target, action.sub_slot_index, action.int_val).ok;
        default:
            return false;
    }
}

void SurfaceBridge::send_full_snapshot(const std::string& device_id) {
    auto tracks = engine_.tracks();
    auto hs = engine_.host_state();
    std::lock_guard<std::mutex> lk(mu_);
    auto it = devices_.find(device_id);
    if (it == devices_.end()) return;
    auto& dev = it->second;

    BridgeAction st;
    st.device_id = device_id;
    st.source = ActionSource::HostFeedback;
    st.op_kind = ActionOpKind::StateNotify;
    st.target_mode = TargetMode::BridgeSystem;
    st.param = ControlParam::HostState;
    st.text_val = core::host_state_name(hs);
    dev.egress.push_reliable(std::move(st));

    BridgeAction bo;
    bo.device_id = device_id;
    bo.source = ActionSource::HostFeedback;
    bo.op_kind = ActionOpKind::StateNotify;
    bo.target_mode = TargetMode::BridgeSystem;
    bo.param = ControlParam::BankOffset;
    bo.int_val = static_cast<int32_t>(dev.cfg.bank_offset);
    dev.egress.push_reliable(std::move(bo));

    BridgeAction bl;
    bl.device_id = device_id;
    bl.source = ActionSource::HostFeedback;
    bl.op_kind = ActionOpKind::StateNotify;
    bl.target_mode = TargetMode::BridgeSystem;
    bl.param = ControlParam::BankLinkPt;
    bl.bool_val = dev.cfg.bank_link_pt;
    dev.egress.push_reliable(std::move(bl));

    // Push self identity & cooperation mode so Web/Desktop consoles always know which desk they are!
    BridgeAction id_act;
    id_act.device_id = device_id;
    id_act.source = ActionSource::HostFeedback;
    id_act.op_kind = ActionOpKind::StateNotify;
    id_act.target_mode = TargetMode::BridgeSystem;
    id_act.param = ControlParam::DeviceIdentityNotify;
    id_act.text_val = dev.cfg.device_id + "|" + follow_mode_name(dev.cfg.follow_mode) + "|" +
                      dev.cfg.bank_group + "|" + dev.cfg.profile_id;
    id_act.bank_slot_index = dev.cfg.bank_offset;
    id_act.sub_slot_index = dev.cfg.bank_size;
    id_act.int_val = dev.cfg.group_order;
    dev.egress.push_reliable(std::move(id_act));

    for (uint32_t i = 0; i < dev.cfg.bank_size; ++i) {
        uint32_t idx = dev.cfg.bank_offset + i;
        BridgeAction nm;
        nm.device_id = device_id;
        nm.source = ActionSource::HostFeedback;
        nm.op_kind = ActionOpKind::StateNotify;
        nm.target_mode = TargetMode::BankSlot;
        nm.bank_slot_index = i;
        nm.param = ControlParam::None;

        if (idx < tracks.size()) {
            const auto& t = tracks[idx];
            auto push_strip = [&](ControlParam p, float v, bool b, const std::string& txt) {
                BridgeAction a;
                a.device_id = device_id;
                a.source = ActionSource::HostFeedback;
                a.op_kind = ActionOpKind::StateNotify;
                a.target_mode = TargetMode::BankSlot;
                a.bank_slot_index = i;
                a.param = p;
                a.axes.push_back({"v", v, true});
                a.bool_val = b;
                a.text_val = txt;
                dev.egress.push_reliable(std::move(a));
            };
            push_strip(ControlParam::Fader, t.fader_norm, false, t.fader_text);
            push_strip(ControlParam::Pan, t.pan_norm, false, t.name);
            push_strip(ControlParam::Mute, 0.0f, t.mute, t.color_hex);
            push_strip(ControlParam::Solo, 0.0f, t.solo, "");
            push_strip(ControlParam::Select, 0.0f, t.selected, "");
            push_strip(ControlParam::RecordArm, 0.0f, t.rec_arm, "");
            push_strip(ControlParam::InputMonitor, 0.0f, t.input_monitor, "");
        } else {
            // Clear unused strip slots cleanly (e.g. partial last bank page)
            auto push_empty = [&](ControlParam p, float v, bool b, const std::string& txt) {
                BridgeAction a;
                a.device_id = device_id;
                a.source = ActionSource::HostFeedback;
                a.op_kind = ActionOpKind::StateNotify;
                a.target_mode = TargetMode::BankSlot;
                a.bank_slot_index = i;
                a.param = p;
                a.axes.push_back({"v", v, false});
                a.bool_val = b;
                a.text_val = txt;
                a.meter_avail = core::MeterAvailability::Unavailable;
                dev.egress.push_reliable(std::move(a));
            };
            push_empty(ControlParam::Fader, 0.0f, false, "");
            push_empty(ControlParam::Pan, 0.0f, false, "");
            push_empty(ControlParam::Mute, 0.0f, false, "#333333");
            push_empty(ControlParam::Solo, 0.0f, false, "");
            push_empty(ControlParam::Select, 0.0f, false, "");
            push_empty(ControlParam::RecordArm, 0.0f, false, "");
            push_empty(ControlParam::MeterMain, -1.0f, false, "");
        }
    }
    egress_dirty_ = true;
    egress_cv_.notify_one();
}

void SurfaceBridge::on_host_feedback(const core::HostFeedbackEvent& ev) {
    if (ev.kind == core::HostFeedbackEvent::Kind::TracksUpdated) {
        auto trks = engine_.tracks();
        const uint64_t cur_epoch = engine_.identity().conn_epoch;
        std::vector<std::string> dev_ids;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const bool epoch_rotated = (cur_epoch != 0 && cur_epoch != last_seen_conn_epoch_);
            if (cur_epoch != 0) last_seen_conn_epoch_ = cur_epoch;
            for (auto& [dev_id, dev] : devices_) {
                // On reconnect / conn_epoch rotation, upstream strip & EUBM meter subscriptions were cleared
                // even if TrackKeys are identical -> clear cached current_strip_tracks so all strips re-acquire!
                if (epoch_rotated) {
                    dev.current_strip_tracks.clear();
                }
                sync_device_upstream_subscriptions_locked(dev);
                dev.cfg.device_view_rev += 1;
                dev_ids.push_back(dev_id);

                BridgeAction tu;
                tu.device_id = dev_id;
                tu.source = ActionSource::HostFeedback;
                tu.op_kind = ActionOpKind::StateNotify;
                tu.target_mode = TargetMode::BridgeSystem;
                tu.param = ControlParam::TracksUpdatedNotify;
                tu.int_val = static_cast<int32_t>(trks.size());
                tu.timestamp_ms = ev.event_mono_ms;
                dev.egress.push_reliable(std::move(tu));
            }
            egress_dirty_ = true;
            egress_cv_.notify_one();
        }
        for (const auto& id : dev_ids) {
            send_full_snapshot(id);
        }
        BridgeAction gtu;
        gtu.source = ActionSource::HostFeedback;
        gtu.op_kind = ActionOpKind::StateNotify;
        gtu.target_mode = TargetMode::BridgeSystem;
        gtu.param = ControlParam::TracksUpdatedNotify;
        gtu.int_val = static_cast<int32_t>(trks.size());
        gtu.timestamp_ms = ev.event_mono_ms;
        emit_global_event(gtu);
        return;
    }

    if (ev.kind == core::HostFeedbackEvent::Kind::AttentionChanged) {
        std::lock_guard<std::mutex> lk(mu_);
        if (ev.track_index == UINT32_MAX || ev.track.guid.empty()) {
            attention_track_.reset();
        } else {
            attention_track_ = ev.track;
        }
        return;
    }

    if (ev.kind == core::HostFeedbackEvent::Kind::DawLeftmostBankChanged) {
        std::vector<std::string> moved_devs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            moved_devs = apply_link_s1_layout_locked(static_cast<int32_t>(ev.track_index));
        }
        for (const auto& id : moved_devs) send_full_snapshot(id);
        if (!moved_devs.empty()) notify_devices_changed(device_count());
        return;
    }

    if (ev.kind == core::HostFeedbackEvent::Kind::DawFocusChanged) {
        auto tracks = engine_.tracks();
        int focused_idx = -1;
        for (size_t i = 0; i < tracks.size(); ++i) {
            if (tracks[i].key == ev.track) { focused_idx = static_cast<int>(i); break; }
        }
        if (focused_idx < 0) return;
        std::vector<std::string> moved_devs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            selected_track_ = ev.track;
            uint32_t u_idx = static_cast<uint32_t>(focused_idx);

            // Handle LinkedBank groups cleanly as one wide console!
            std::set<std::string> handled_linked_groups;
            for (auto& [dev_id, dev] : devices_) {
                if (dev.cfg.follow_mode == DeviceFollowMode::LinkedBank && !dev.cfg.bank_group.empty()) {
                    if (handled_linked_groups.count(dev.cfg.bank_group) > 0) continue;
                    handled_linked_groups.insert(dev.cfg.bank_group);
                    uint32_t base_off = UINT32_MAX;
                    uint32_t group_width = 0;
                    bool any_link = false;
                    bool any_holding = false;
                    for (const auto& [_, m] : devices_) {
                        if (m.cfg.follow_mode == DeviceFollowMode::LinkedBank && m.cfg.bank_group == dev.cfg.bank_group) {
                            base_off = std::min(base_off, m.cfg.bank_offset);
                            group_width += std::max<uint32_t>(1, m.cfg.bank_size);
                            if (m.cfg.bank_link_pt) any_link = true;
                            if (!m.gesture_locked_tracks.empty()) any_holding = true;
                        }
                    }
                    if (!any_link || any_holding || group_width == 0) continue;
                    if (u_idx < base_off || u_idx >= base_off + group_width) {
                        uint32_t new_base = (u_idx / group_width) * group_width;
                        auto aff = apply_linked_group_layout_locked(dev.cfg.bank_group, new_base);
                        moved_devs.insert(moved_devs.end(), aff.begin(), aff.end());
                    }
                    continue;
                }

                if (dev.cfg.follow_mode == DeviceFollowMode::FollowSelected) {
                    if (!dev.gesture_locked_tracks.empty()) continue;
                    uint32_t step = std::max<uint32_t>(1, dev.cfg.bank_size);
                    if (u_idx < dev.cfg.bank_offset || u_idx >= dev.cfg.bank_offset + step) {
                        dev.cfg.bank_offset = (u_idx / step) * step;
                        dev.cfg.device_view_rev += 1;
                        sync_device_upstream_subscriptions_locked(dev);
                        moved_devs.push_back(dev_id);
                    }
                    continue;
                }

                if (!dev.cfg.bank_link_pt || !dev.gesture_locked_tracks.empty()) continue;
                uint32_t step = std::max<uint32_t>(1, dev.cfg.bank_size);
                if (u_idx < dev.cfg.bank_offset || u_idx >= dev.cfg.bank_offset + step) {
                    dev.cfg.bank_offset = (u_idx / step) * step;
                    dev.cfg.device_view_rev += 1;
                    sync_device_upstream_subscriptions_locked(dev);
                    moved_devs.push_back(dev_id);
                }
            }
            // Also notify clients (e.g. Web Surround Panner "Follow Pro Tools Focus") of live DAW focus!
            for (auto& [dev_id, dev] : devices_) {
                BridgeAction fa;
                fa.device_id = dev_id;
                fa.source = ActionSource::HostFeedback;
                fa.op_kind = ActionOpKind::StateNotify;
                fa.target_mode = TargetMode::BridgeSystem;
                fa.param = ControlParam::DawFocusNotify;
                fa.int_val = static_cast<int32_t>(ev.track_index);
                fa.text_val = ev.display_text;
                fa.timestamp_ms = ev.event_mono_ms;
                dev.egress.push_reliable(std::move(fa));
            }
            egress_dirty_ = true;
            egress_cv_.notify_one();
        }
        for (const auto& id : moved_devs) {
            send_full_snapshot(id);
        }
        BridgeAction gfa;
        gfa.source = ActionSource::HostFeedback;
        gfa.op_kind = ActionOpKind::StateNotify;
        gfa.target_mode = TargetMode::BridgeSystem;
        gfa.param = ControlParam::DawFocusNotify;
        gfa.int_val = static_cast<int32_t>(ev.track_index);
        gfa.text_val = ev.display_text;
        gfa.timestamp_ms = ev.event_mono_ms;
        emit_global_event(gfa);
        return;
    }

    if (ev.kind == core::HostFeedbackEvent::Kind::PanParamChanged) {
        BridgeAction ga;
        ga.source = ActionSource::HostFeedback;
        ga.op_kind = ActionOpKind::StateNotify;
        ga.target_mode = TargetMode::BridgeSystem;
        ga.param = ControlParam::PanParamNotify;
        ga.bank_slot_index = ev.track_index;
        ga.int_val = static_cast<int32_t>(ev.raw_int);
        ga.sub_slot_index = ev.max_val;
        ga.text_val = ev.switch_name;
        ga.extra_text = ev.display_text;
        ga.timestamp_ms = ev.event_mono_ms;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [dev_id, dev] : devices_) {
                BridgeAction a = ga;
                a.device_id = dev_id;
                dev.egress.push_continuous("panp:" + std::to_string(ev.track_index) + ":" + ev.switch_name, std::move(a));
            }
            egress_dirty_ = true;
            egress_cv_.notify_one();
        }
        emit_global_event(ga);
        return;
    }

    auto tracks = engine_.tracks();
    bool pushed = false;
    std::lock_guard<std::mutex> lk(mu_);

    for (auto& [dev_id, dev] : devices_) {
        if (ev.kind == core::HostFeedbackEvent::Kind::HostStateChanged) {
            if (ev.host_state != core::HostState::Ready) {
                // Upstream connection / session unloaded -> force fresh strip & meter re-acquire on next READY!
                dev.current_strip_tracks.clear();
            }
            BridgeAction a;
            a.device_id = dev_id;
            a.source = ActionSource::HostFeedback;
            a.op_kind = ActionOpKind::StateNotify;
            a.target_mode = TargetMode::BridgeSystem;
            a.param = ControlParam::HostState;
            a.text_val = core::host_state_name(ev.host_state);
            a.timestamp_ms = ev.event_mono_ms;
            dev.egress.push_reliable(std::move(a));
            pushed = true;
            continue;
        }
        if (ev.kind == core::HostFeedbackEvent::Kind::TransportChanged) {
            BridgeAction a;
            a.device_id = dev_id;
            a.source = ActionSource::HostFeedback;
            a.op_kind = ActionOpKind::StateNotify;
            a.target_mode = TargetMode::GlobalTransport;
            a.bool_val = ev.bool_value;
            if (ev.switch_name == "play") a.param = ControlParam::TransportPlay;
            else if (ev.switch_name == "stop") a.param = ControlParam::TransportStop;
            else if (ev.switch_name == "record") a.param = ControlParam::TransportRecord;
            else if (ev.switch_name == "loop") a.param = ControlParam::TransportLoop;
            a.timestamp_ms = ev.event_mono_ms;
            dev.egress.push_reliable(std::move(a));
            pushed = true;
            continue;
        }

        // Map TrackKey to this device's current Bank view!
        for (uint32_t i = 0; i < dev.cfg.bank_size; ++i) {
            uint32_t idx = dev.cfg.bank_offset + i;
            if (idx >= tracks.size() || !(tracks[idx].key == ev.track)) continue;

            if (ev.kind == core::HostFeedbackEvent::Kind::FaderChanged) {
                // Touch guard: do not echo fader position back to a device actively holding that track!
                bool holding_this = false;
                for (const auto& [_, locked] : dev.gesture_locked_tracks) {
                    if (locked == ev.track) { holding_this = true; break; }
                }
                if (holding_this) continue;

                BridgeAction a;
                a.device_id = dev_id;
                a.source = ActionSource::HostFeedback;
                a.op_kind = ActionOpKind::StateNotify;
                a.target_mode = TargetMode::BankSlot;
                a.bank_slot_index = i;
                a.param = ControlParam::Fader;
                a.axes.push_back({"v", ev.value_norm, true});
                a.text_val = ev.display_text;
                a.timestamp_ms = ev.event_mono_ms;
                dev.egress.push_continuous("fader:" + std::to_string(i), std::move(a));
                pushed = true;
            } else if (ev.kind == core::HostFeedbackEvent::Kind::MeterChanged && dev.cfg.subscribe_meters) {
                std::string mkey = "meter:" + std::to_string(i) + ":" + std::to_string(ev.meter_func);
                if (dev.cfg.meter_min_interval_ms > 0 && ev.event_mono_ms > 0) {
                    auto lit = dev.last_meter_push_ms.find(mkey);
                    if (lit != dev.last_meter_push_ms.end() &&
                        (ev.event_mono_ms - lit->second) < dev.cfg.meter_min_interval_ms) {
                        continue;  // Rate-limited to device meter FPS (e.g. ~30 FPS)!
                    }
                    dev.last_meter_push_ms[mkey] = ev.event_mono_ms;
                }
                BridgeAction a;
                a.device_id = dev_id;
                a.source = ActionSource::HostFeedback;
                a.op_kind = ActionOpKind::StateNotify;
                a.target_mode = TargetMode::BankSlot;
                a.bank_slot_index = i;
                a.param = (ev.meter_func == 73) ? ControlParam::MeterGR : ControlParam::MeterMain;
                a.meter_avail = ev.meter_avail;
                float norm = std::clamp((ev.meter_db + 60.0f) / 60.0f, 0.0f, 1.0f);
                a.axes.push_back({"v", norm, ev.meter_avail != core::MeterAvailability::Unavailable});
                a.timestamp_ms = ev.event_mono_ms;
                dev.egress.push_continuous(mkey, std::move(a));
                pushed = true;
            } else if (ev.kind == core::HostFeedbackEvent::Kind::SwitchChanged) {
                BridgeAction a;
                a.device_id = dev_id;
                a.source = ActionSource::HostFeedback;
                a.op_kind = ActionOpKind::StateNotify;
                a.target_mode = TargetMode::BankSlot;
                a.bank_slot_index = i;
                a.bool_val = ev.bool_value;
                if (ev.switch_name == "mute") a.param = ControlParam::Mute;
                else if (ev.switch_name == "solo") a.param = ControlParam::Solo;
                else if (ev.switch_name == "select") a.param = ControlParam::Select;
                else if (ev.switch_name == "rec") a.param = ControlParam::RecordArm;
                else if (ev.switch_name == "input_mon") a.param = ControlParam::InputMonitor;
                a.timestamp_ms = ev.event_mono_ms;
                dev.egress.push_reliable(std::move(a));
                pushed = true;
            } else if (ev.kind == core::HostFeedbackEvent::Kind::TrackColorChanged) {
                BridgeAction a;
                a.device_id = dev_id;
                a.source = ActionSource::HostFeedback;
                a.op_kind = ActionOpKind::StateNotify;
                a.target_mode = TargetMode::BankSlot;
                a.bank_slot_index = i;
                a.param = ControlParam::TrackColor;
                a.text_val = ev.display_text;
                a.timestamp_ms = ev.event_mono_ms;
                dev.egress.push_reliable(std::move(a));
                pushed = true;
            }
        }
    }
    if (pushed) {
        egress_dirty_ = true;
        egress_cv_.notify_one();
    }
}

void SurfaceBridge::flush_egress() {
    std::vector<std::pair<DeviceSendFn, std::vector<BridgeAction>>> batches;
    {
        std::lock_guard<std::mutex> lk(mu_);
        egress_dirty_ = false;
        for (auto& [_, dev] : devices_) {
            if (!dev.send_fn) continue;
            auto items = dev.egress.drain();
            if (!items.empty()) {
                batches.emplace_back(dev.send_fn, std::move(items));
            }
        }
    }
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    for (const auto& [fn, items] : batches) {
        for (const auto& a : items) {
            fn(a);
            if (a.source == ActionSource::HostFeedback && a.timestamp_ms > 0 &&
                (a.param == ControlParam::Fader || a.param == ControlParam::Mute ||
                 a.param == ControlParam::Solo || a.param == ControlParam::RecordArm ||
                 a.param == ControlParam::InputMonitor)) {
                double dt = static_cast<double>(now_ms - a.timestamp_ms);
                if (dt >= 0.0 && dt <= 2000.0) {
                    engine_.record_device_rx_latency_ms(dt);
                }
            }
        }
    }
}

void SurfaceBridge::wait_and_flush_egress(int max_wait_ms) {
    {
        std::unique_lock<std::mutex> lk(mu_);
        egress_cv_.wait_for(lk, std::chrono::milliseconds(max_wait_ms), [&]() { return egress_dirty_; });
    }
    flush_egress();
}

void SurfaceBridge::wake_egress() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        egress_dirty_ = true;
    }
    egress_cv_.notify_all();
}

DeviceViewConfig SurfaceBridge::get_device_view(const std::string& device_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = devices_.find(device_id);
    if (it == devices_.end()) return {};
    return it->second.cfg;
}

std::string SurfaceBridge::get_device_profile(const std::string& device_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = devices_.find(device_id);
    if (it == devices_.end()) return "default_osc";
    return it->second.cfg.profile_id.empty() ? "default_osc" : it->second.cfg.profile_id;
}

bool SurfaceBridge::update_device_config(const std::string& device_id, const DeviceConfigPatch& patch) {
    std::vector<std::string> to_snapshot;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = devices_.find(device_id);
        if (it == devices_.end()) return false;
        auto& dev = it->second;
        const auto old_mode = dev.cfg.follow_mode;
        const auto old_group = dev.cfg.bank_group;

        if (patch.profile_id.has_value() && !patch.profile_id->empty()) dev.cfg.profile_id = *patch.profile_id;
        if (patch.follow_mode.has_value()) dev.cfg.follow_mode = *patch.follow_mode;
        if (patch.bank_group.has_value() && !patch.bank_group->empty()) dev.cfg.bank_group = *patch.bank_group;
        if (patch.group_order.has_value()) dev.cfg.group_order = *patch.group_order;
        if (patch.s1_track_offset.has_value()) dev.cfg.s1_track_offset = *patch.s1_track_offset;
        if (patch.bank_size.has_value() && *patch.bank_size >= 1 && *patch.bank_size <= 64) {
            dev.cfg.bank_size = *patch.bank_size;
        }
        if (patch.bank_offset.has_value()) dev.cfg.bank_offset = *patch.bank_offset;
        if (patch.bank_link_pt.has_value()) dev.cfg.bank_link_pt = *patch.bank_link_pt;
        if (patch.meter_min_interval_ms.has_value()) dev.cfg.meter_min_interval_ms = *patch.meter_min_interval_ms;
        dev.cfg.device_view_rev += 1;
        saved_configs_[device_id] = dev.cfg;

        if (dev.cfg.follow_mode == DeviceFollowMode::LinkS1) {
            auto coex = engine_.coexistence_status();
            int32_t base = (coex.daw_leftmost_track_idx >= 0) ? coex.daw_leftmost_track_idx : last_s1_leftmost_idx_;
            to_snapshot = apply_link_s1_layout_locked(base);
        } else if (dev.cfg.follow_mode == DeviceFollowMode::LinkedBank && !dev.cfg.bank_group.empty()) {
            // Find current group anchor offset (from existing linked peers if any, else this device)
            uint32_t base = dev.cfg.bank_offset;
            bool found_peer = false;
            for (const auto& [mid, m] : devices_) {
                if (mid == device_id) continue;
                if (m.cfg.follow_mode == DeviceFollowMode::LinkedBank && m.cfg.bank_group == dev.cfg.bank_group) {
                    if (!found_peer || m.cfg.bank_offset < base) {
                        base = m.cfg.bank_offset;
                        found_peer = true;
                    }
                }
            }
            if (patch.bank_offset.has_value()) base = *patch.bank_offset;
            to_snapshot = apply_linked_group_layout_locked(dev.cfg.bank_group, base);
        } else if (dev.cfg.follow_mode == DeviceFollowMode::Mirror && !dev.cfg.bank_group.empty()) {
            uint32_t shared_off = dev.cfg.bank_offset;
            if (!patch.bank_offset.has_value()) {
                for (const auto& [mid, m] : devices_) {
                    if (mid != device_id && m.cfg.follow_mode == DeviceFollowMode::Mirror &&
                        m.cfg.bank_group == dev.cfg.bank_group) {
                        shared_off = m.cfg.bank_offset;
                        break;
                    }
                }
            }
            for (auto& [mid, m] : devices_) {
                if (m.cfg.follow_mode == DeviceFollowMode::Mirror && m.cfg.bank_group == dev.cfg.bank_group) {
                    m.cfg.bank_offset = shared_off;
                    m.cfg.device_view_rev += 1;
                    sync_device_upstream_subscriptions_locked(m);
                    to_snapshot.push_back(mid);
                }
            }
        } else {
            sync_device_upstream_subscriptions_locked(dev);
            to_snapshot.push_back(device_id);
        }

        // If device left an old LinkedBank group, re-pack the remaining old group cleanly!
        if (old_mode == DeviceFollowMode::LinkedBank &&
            (dev.cfg.follow_mode != DeviceFollowMode::LinkedBank || dev.cfg.bank_group != old_group) &&
            !old_group.empty()) {
            uint32_t old_base = 0;
            bool found = false;
            for (const auto& [_, m] : devices_) {
                if (m.cfg.follow_mode == DeviceFollowMode::LinkedBank && m.cfg.bank_group == old_group) {
                    if (!found || m.cfg.bank_offset < old_base) { old_base = m.cfg.bank_offset; found = true; }
                }
            }
            if (found) {
                auto extra = apply_linked_group_layout_locked(old_group, old_base);
                to_snapshot.insert(to_snapshot.end(), extra.begin(), extra.end());
            }
        }
    }
    std::set<std::string> uniq(to_snapshot.begin(), to_snapshot.end());
    for (const auto& id : uniq) send_full_snapshot(id);
    notify_devices_changed(device_count());
    return true;
}

std::vector<DeviceStatusSnapshot> SurfaceBridge::list_devices() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<DeviceStatusSnapshot> out;
    out.reserve(devices_.size());
    for (const auto& [_, dev] : devices_) {
        DeviceStatusSnapshot s;
        s.cfg = dev.cfg;
        s.dropped_backpressure = dev.egress.dropped_overwritten_count();
        s.active_gestures = dev.gesture_locked_tracks.size();
        out.push_back(std::move(s));
    }
    return out;
}

size_t SurfaceBridge::device_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return devices_.size();
}

uint64_t SurfaceBridge::total_dropped_backpressure() const {
    std::lock_guard<std::mutex> lk(mu_);
    uint64_t sum = 0;
    for (const auto& [_, dev] : devices_) {
        sum += dev.egress.dropped_overwritten_count();
    }
    return sum;
}

}  // namespace opendof::bridge
