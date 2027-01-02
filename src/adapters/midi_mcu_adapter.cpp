#include "adapters/midi_mcu_adapter.hpp"
#include "common/str_utils.hpp"

#include <algorithm>
#include <cmath>
#include <set>

namespace opendof::adapters {

namespace {

std::string join_cells(const std::array<std::string, 8>& cells) {
    std::string out;
    out.reserve(56);
    for (const auto& c : cells) out += mcu::format_mcu_cell_7(c);
    return out;
}

}  // namespace

MidiMcuAdapter::MidiMcuAdapter(bridge::SurfaceBridge& bridge,
                               profiles::ProfileRegistry& profiles,
                               std::unique_ptr<platform::IMidiBackend> midi_backend)
    : bridge_(bridge),
      profiles_(profiles),
      midi_(midi_backend ? std::move(midi_backend) : platform::create_default_midi_backend()) {}

MidiMcuAdapter::~MidiMcuAdapter() {
    stop();
}

void MidiMcuAdapter::set_ports_changed_callback(PortsChangedCb cb) {
    std::lock_guard<std::mutex> lk(mu_);
    ports_changed_cb_ = std::move(cb);
}

void MidiMcuAdapter::notify_ports_changed(size_t count) {
    PortsChangedCb cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = ports_changed_cb_;
    }
    if (cb) cb(count);
}

bool MidiMcuAdapter::start(bool auto_discover) {
    if (running_.exchange(true)) return true;
    if (!midi_) {
        running_.store(false);
        return false;
    }
    bool ok = midi_->start(
        [this](const std::string& port, const uint8_t* data, size_t len) { on_midi_rx(port, data, len); },
        [this]() {
            if (running_.load()) reconcile_os_ports();
        });
    if (!ok) {
        running_.store(false);
        return false;
    }
    inbound_thread_ = std::thread(&MidiMcuAdapter::inbound_worker_loop, this);
    if (auto_discover) {
        auto_discover_and_attach();
    }
    return true;
}

void MidiMcuAdapter::stop() {
    if (!running_.exchange(false)) return;
    inbound_cv_.notify_all();
    if (inbound_thread_.joinable()) inbound_thread_.join();
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [nm, _] : units_) names.push_back(nm);
    }
    for (const auto& nm : names) detach_port(nm);
    if (midi_) midi_->stop();
}

void MidiMcuAdapter::flush_inbound_queue() {
    std::unique_lock<std::mutex> lk(inbound_mu_);
    inbound_idle_cv_.wait(lk, [this]() {
        return !running_.load() || (inbound_queue_.empty() && !inbound_busy_);
    });
}

void MidiMcuAdapter::enqueue_inbound_actions(std::vector<bridge::BridgeAction>& actions) {
    if (actions.empty()) return;
    {
        std::lock_guard<std::mutex> lk(inbound_mu_);
        for (auto& a : actions) {
            // Bound queue defensively against runaway MIDI floods while never dropping touches or bank events
            if (inbound_queue_.size() > 2048 && a.param == bridge::ControlParam::Fader) continue;
            inbound_queue_.push_back(std::move(a));
        }
    }
    inbound_cv_.notify_one();
}

void MidiMcuAdapter::inbound_worker_loop() {
    while (true) {
        bridge::BridgeAction act;
        {
            std::unique_lock<std::mutex> lk(inbound_mu_);
            inbound_cv_.wait(lk, [this]() { return !running_.load() || !inbound_queue_.empty(); });
            if (!running_.load() && inbound_queue_.empty()) break;
            if (inbound_queue_.empty()) continue;
            act = std::move(inbound_queue_.front());
            inbound_queue_.pop_front();
            inbound_busy_ = true;
        }
        bridge_.handle_device_action(act);
        {
            std::lock_guard<std::mutex> lk(inbound_mu_);
            inbound_busy_ = false;
            if (inbound_queue_.empty()) inbound_idle_cv_.notify_all();
        }
    }
    inbound_idle_cv_.notify_all();
}

void MidiMcuAdapter::send_meter_init(const McuUnitState& unit) {
    if (!midi_ || !unit.enable_meters) return;
    auto gm = mcu::build_global_meter_mode_sysex(unit.sysex_dev_id, unit.vertical_meters);
    midi_->send_bytes(unit.port_name, gm.data(), gm.size());
    for (uint8_t ch = 0; ch < 8; ++ch) {
        auto cm = mcu::build_meter_mode_sysex(unit.sysex_dev_id, ch, 0x07u);
        midi_->send_bytes(unit.port_name, cm.data(), cm.size());
    }
}

void MidiMcuAdapter::send_assign_leds(const McuUnitState& unit) {
    if (!midi_) return;
    midi_->send_short(unit.port_name, 0x90, mcu::NOTE_ASSIGN_PAN, unit.vpot_mode == VPotMode::Pan ? 0x7Fu : 0x00u);
    midi_->send_short(unit.port_name, 0x90, mcu::NOTE_ASSIGN_SEND, unit.vpot_mode == VPotMode::Send ? 0x7Fu : 0x00u);
    midi_->send_short(unit.port_name, 0x90, mcu::NOTE_ASSIGN_PLUGIN, unit.vpot_mode == VPotMode::Plugin ? 0x7Fu : 0x00u);
    midi_->send_short(unit.port_name, 0x90, mcu::NOTE_FLIP, unit.flip ? 0x7Fu : 0x00u);
}

bool MidiMcuAdapter::attach_port(const std::string& port_name,
                                 const std::string& profile_id,
                                 int32_t group_order,
                                 bool is_extender,
                                 bool create_virtual) {
    if (!running_.load() || !midi_ || port_name.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (units_.count(port_name) > 0) return true;
    }

    bool opened = create_virtual ? midi_->create_virtual_port(port_name) : midi_->open_port_pair(port_name);
    if (!opened) return false;

    auto prof_opt = profiles_.get_profile(profile_id);
    auto unit = std::make_unique<McuUnitState>();
    unit->port_name = port_name;
    unit->device_id = "mcu:" + port_name;
    unit->profile_id = prof_opt.has_value() ? prof_opt->id : "generic_mcu";
    unit->group_order = group_order;
    unit->is_extender = is_extender;
    unit->is_virtual = create_virtual;

    bridge::DeviceViewConfig cfg;
    cfg.device_id = unit->device_id;
    cfg.transport = "midi_mcu";
    cfg.profile_id = unit->profile_id;
    cfg.bank_size = 8;
    cfg.group_order = group_order;
    cfg.meter_min_interval_ms = 25;

    if (prof_opt.has_value()) {
        const auto& m = prof_opt->mcu;
        unit->sysex_dev_id = is_extender ? m.extender_sysex_device_id : m.sysex_device_id;
        unit->color_sysex_72 = (m.color_sysex_mode == "mcu_72_8color");
        unit->has_master_fader = m.has_master_fader;
        unit->enable_meters = m.meter_enable_sysex;
        unit->vertical_meters = m.vertical_meters;
        unit->soft_key_commands = m.soft_key_commands;
        cfg.bank_size = std::max<uint32_t>(1, std::min<uint32_t>(8, prof_opt->default_bank_size));
        cfg.follow_mode = bridge::parse_follow_mode(m.default_follow_mode);
        cfg.bank_group = m.default_bank_group.empty() ? unit->profile_id : m.default_bank_group;
        cfg.meter_min_interval_ms = prof_opt->default_meter_fps > 0 ? (1000 / prof_opt->default_meter_fps) : 0;
    } else {
        unit->sysex_dev_id = is_extender ? mcu::SYSEX_DEV_MCU_XT : mcu::SYSEX_DEV_MCU;
    }

    size_t attached_cnt = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        McuUnitState* uptr = unit.get();
        units_[port_name] = std::move(unit);
        attached_cnt = units_.size();
        send_meter_init(*uptr);
        send_assign_leds(*uptr);
    }

    bridge_.register_device(cfg, [this, port_name](const bridge::BridgeAction& act) {
        on_bridge_action(port_name, act);
    });
    notify_ports_changed(attached_cnt);
    return true;
}

bool MidiMcuAdapter::detach_port(const std::string& port_name) {
    std::string dev_id;
    uint8_t sysex_id = mcu::SYSEX_DEV_MCU;
    std::vector<bridge::BridgeAction> releases;
    size_t remaining = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = units_.find(port_name);
        if (it == units_.end()) return false;
        collect_release_all_touches_locked(*it->second, releases);
        dev_id = it->second->device_id;
        sysex_id = it->second->sysex_dev_id;
        units_.erase(it);
        remaining = units_.size();
    }
    for (const auto& rel : releases) {
        bridge_.handle_device_action(rel);
    }
    bridge_.unregister_device(dev_id);
    if (midi_) {
        auto off = mcu::build_all_leds_off_sysex(sysex_id);
        midi_->send_bytes(port_name, off.data(), off.size());
        midi_->close_port_pair(port_name);
    }
    notify_ports_changed(remaining);
    return true;
}

bool MidiMcuAdapter::resync_port(const std::string& port_name) {
    if (!running_.load()) return false;
    std::string dev_id;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = units_.find(port_name);
        if (it == units_.end()) return false;
        auto& u = *it->second;
        u.last_sent_row0.clear();
        u.last_sent_row1.clear();
        send_meter_init(u);
        send_assign_leds(u);
        dev_id = u.device_id;
    }
    bridge::BridgeAction sync;
    sync.device_id = dev_id;
    sync.source = bridge::ActionSource::DeviceInput;
    sync.op_kind = bridge::ActionOpKind::Momentary;
    sync.target_mode = bridge::TargetMode::BridgeSystem;
    sync.param = bridge::ControlParam::RequestSync;
    return bridge_.handle_device_action(sync);
}

size_t MidiMcuAdapter::reconcile_os_ports() {
    if (!midi_ || !running_.load()) return 0;
    auto os_ports = midi_->list_ports();
    std::set<std::string> live_names;
    for (const auto& p : os_ports) {
        if (p.is_input || p.is_output) live_names.insert(p.name);
    }
    std::vector<std::string> vanished;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [nm, u] : units_) {
            if (!u->is_virtual && live_names.count(nm) == 0) {
                vanished.push_back(nm);
            }
        }
    }
    for (const auto& nm : vanished) {
        detach_port(nm);
    }
    return auto_discover_and_attach();
}

size_t MidiMcuAdapter::auto_discover_and_attach() {
    if (!midi_ || !running_.load()) return 0;
    auto os_ports = midi_->list_ports();
    auto all_profiles = profiles_.list_profiles();

    size_t attached_now = 0;
    for (const auto& prof : all_profiles) {
        if (prof.transport != "midi_mcu" || prof.mcu.port_match.empty()) continue;
        std::string match_low = common::to_lower_copy(prof.mcu.port_match);

        // Collect all matching OS ports (excluding our own virtual ports unless matched explicitly)
        std::vector<std::string> matched;
        for (const auto& p : os_ports) {
            if (!p.is_input || !p.is_output || p.is_virtual) continue;
            if (common::to_lower_copy(p.name).find(match_low) == std::string::npos) continue;

            // Special rule for SSL 360° UF8: auto-attach ONLY Layer 1 ports (1..4), never all 12 ports across 3 layers!
            if (prof.id == "ssl_uf8_mcu") {
                int port_num = 0;
                auto pos = p.name.find_last_not_of("0123456789");
                if (pos != std::string::npos && pos + 1 < p.name.size()) {
                    try { port_num = std::stoi(p.name.substr(pos + 1)); } catch (...) { port_num = 0; }
                }
                if (port_num < 1 || port_num > 4) continue;
            }
            matched.push_back(p.name);
        }
        std::sort(matched.begin(), matched.end());
        for (size_t i = 0; i < matched.size(); ++i) {
            bool already = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                already = (units_.count(matched[i]) > 0);
            }
            if (already) continue;
            bool is_ext = (i > 0) || (common::to_lower_copy(matched[i]).find("ext") != std::string::npos);
            if (attach_port(matched[i], prof.id, static_cast<int32_t>(i), is_ext, false)) {
                ++attached_now;
            }
        }
    }
    return attached_now;
}

std::vector<platform::MidiPortInfo> MidiMcuAdapter::list_os_ports() const {
    return midi_ ? midi_->list_ports() : std::vector<platform::MidiPortInfo>{};
}

std::vector<std::string> MidiMcuAdapter::attached_ports() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> out;
    out.reserve(units_.size());
    for (const auto& [nm, _] : units_) out.push_back(nm);
    return out;
}

std::vector<McuAttachedPortInfo> MidiMcuAdapter::list_attached_units() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<McuAttachedPortInfo> out;
    out.reserve(units_.size());
    for (const auto& [_, u] : units_) {
        McuAttachedPortInfo info;
        info.port_name = u->port_name;
        info.device_id = u->device_id;
        info.profile_id = u->profile_id;
        info.group_order = u->group_order;
        info.is_extender = u->is_extender;
        info.is_virtual = u->is_virtual;
        info.sysex_dev_id = u->sysex_dev_id;
        out.push_back(std::move(info));
    }
    return out;
}

void MidiMcuAdapter::collect_release_all_touches_locked(McuUnitState& unit,
                                                        std::vector<bridge::BridgeAction>& out_actions) {
    for (uint8_t ch = 0; ch < 8; ++ch) {
        if (unit.touch_mask & (1u << ch)) {
            unit.touch_mask &= static_cast<uint16_t>(~(1u << ch));
            bridge::BridgeAction a;
            a.device_id = unit.device_id;
            a.gesture_id = unit.strip_gesture_ids[ch];
            a.source = bridge::ActionSource::DeviceInput;
            a.op_kind = bridge::ActionOpKind::Momentary;
            a.target_mode = bridge::TargetMode::BankSlot;
            a.bank_slot_index = ch;
            a.param = bridge::ControlParam::FaderTouch;
            a.bool_val = false;
            a.capacitive_touch = true;
            out_actions.push_back(std::move(a));
            unit.strip_gesture_ids[ch] = 0;
        }
    }
}

void MidiMcuAdapter::flush_lcd_if_changed(McuUnitState& unit, uint8_t row) {
    if (!midi_) return;
    const auto& cells = (row == 0) ? unit.lcd_row0 : unit.lcd_row1;
    std::string joined = join_cells(cells);
    std::string& prev = (row == 0) ? unit.last_sent_row0 : unit.last_sent_row1;
    if (joined == prev) return;
    prev = joined;
    auto sysex = mcu::build_lcd_row_sysex(unit.sysex_dev_id, row, cells);
    midi_->send_bytes(unit.port_name, sysex.data(), sysex.size());
}

void MidiMcuAdapter::on_midi_rx(const std::string& port_name, const uint8_t* data, size_t len) {
    std::vector<bridge::BridgeAction> actions;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = units_.find(port_name);
        if (it == units_.end()) return;
        auto parsed = it->second->parser.feed(data, len);
        for (const auto& msg : parsed) {
            handle_parsed_msg_locked(*it->second, msg, actions);
        }
    }
    // Enqueue to dedicated non-realtime worker so CoreMIDI read_proc returns in <10us and never blocks on EUCON RPCs!
    enqueue_inbound_actions(actions);
}

void MidiMcuAdapter::handle_parsed_msg_locked(McuUnitState& unit,
                                              const mcu::MidiPacketMsg& msg,
                                              std::vector<bridge::BridgeAction>& out_actions) {
    // 1. SysEx: passive Logic Control challenge-response handshake (0x01 -> 0x02) + immediate full resync!
    if (msg.is_sysex) {
        if (auto rep = mcu::maybe_build_challenge_reply(msg.sysex.data(), msg.sysex.size()); rep.has_value() && midi_) {
            midi_->send_bytes(unit.port_name, rep->data(), rep->size());
            unit.last_sent_row0.clear();
            unit.last_sent_row1.clear();
            send_meter_init(unit);
            send_assign_leds(unit);
            bridge::BridgeAction sync;
            sync.device_id = unit.device_id;
            sync.source = bridge::ActionSource::DeviceInput;
            sync.op_kind = bridge::ActionOpKind::Momentary;
            sync.target_mode = bridge::TargetMode::BridgeSystem;
            sync.param = bridge::ControlParam::RequestSync;
            sync.int_val = 1;  // Fast instant snapshot from live cached track state (<1ms!)
            out_actions.push_back(std::move(sync));
        }
        return;
    }

    const uint8_t hi = msg.status & 0xF0u;
    const uint8_t ch = msg.status & 0x0Fu;

    // 2. 14-bit Motorized Faders (Pitch Bend 0xE0..0xE7)
    if (hi == 0xE0u && ch < 8u) {
        float norm = mcu::pitch_bend_to_norm(msg.d1, msg.d2);
        bridge::BridgeAction a;
        a.device_id = unit.device_id;
        a.gesture_id = unit.strip_gesture_ids[ch];
        a.source = bridge::ActionSource::DeviceInput;
        a.op_kind = bridge::ActionOpKind::SetValue;
        a.target_mode = bridge::TargetMode::BankSlot;
        a.bank_slot_index = ch;
        if (!unit.flip) {
            unit.fader_norm[ch] = norm;
            a.param = bridge::ControlParam::Fader;
            a.axes.push_back({"v", norm, true});
        } else {
            // Flip mode: fader controls Pan (-1..+1)
            unit.pan_norm[ch] = norm * 2.0f - 1.0f;
            a.param = bridge::ControlParam::Pan;
            a.axes.push_back({"v", unit.pan_norm[ch], true});
        }
        out_actions.push_back(std::move(a));
        return;
    }

    // 3. V-Pot Relative Encoders (CC 0x10..0x17 on Ch 1)
    if (msg.status == 0xB0u && msg.d1 >= mcu::CC_VPOT_DELTA_BASE && msg.d1 < mcu::CC_VPOT_DELTA_BASE + 8u) {
        const uint8_t slot = static_cast<uint8_t>(msg.d1 - mcu::CC_VPOT_DELTA_BASE);
        const int32_t delta = mcu::decode_vpot_delta(msg.d2);
        if (delta == 0) return;

        bridge::BridgeAction a;
        a.device_id = unit.device_id;
        a.source = bridge::ActionSource::DeviceInput;
        a.target_mode = bridge::TargetMode::BankSlot;
        a.bank_slot_index = slot;
        if (unit.flip) {
            // Flip mode: V-Pot controls Fader!
            unit.fader_norm[slot] = std::clamp(unit.fader_norm[slot] + static_cast<float>(delta) * 0.02f, 0.0f, 1.0f);
            a.op_kind = bridge::ActionOpKind::SetValue;
            a.param = bridge::ControlParam::Fader;
            a.axes.push_back({"v", unit.fader_norm[slot], true});
        } else if (unit.vpot_mode == VPotMode::Pan) {
            unit.pan_norm[slot] = std::clamp(unit.pan_norm[slot] + static_cast<float>(delta) * 0.05f, -1.0f, 1.0f);
            a.op_kind = bridge::ActionOpKind::SetValue;
            a.param = bridge::ControlParam::Pan;
            a.axes.push_back({"v", unit.pan_norm[slot], true});
        } else if (unit.vpot_mode == VPotMode::Send) {
            a.op_kind = bridge::ActionOpKind::RelativeDelta;
            a.param = bridge::ControlParam::SendLevelDelta;
            a.sub_slot_index = 0;
            a.int_val = delta * 8;
        } else {
            a.op_kind = bridge::ActionOpKind::RelativeDelta;
            a.param = bridge::ControlParam::PluginParamDelta;
            a.sub_slot_index = 0;
            a.text_val = "0";
            a.int_val = delta * 4;
        }
        out_actions.push_back(std::move(a));
        return;
    }

    // 4. Note On / Note Off (Ch 1, 0x90 / 0x80)
    if (msg.status != 0x90u && msg.status != 0x80u) return;
    const uint8_t note = msg.d1;
    const bool pressed = (msg.status == 0x90u && msg.d2 > 0u);

    // 4a. Capacitive Fader Touch (0x68..0x6F) — track BOTH press and release!
    if (note >= mcu::NOTE_TOUCH_BASE && note < mcu::NOTE_TOUCH_BASE + 8u) {
        const uint8_t slot = static_cast<uint8_t>(note - mcu::NOTE_TOUCH_BASE);
        if (pressed) {
            unit.touch_mask |= static_cast<uint16_t>(1u << slot);
            unit.strip_gesture_ids[slot] = next_gesture_id_.fetch_add(1);
        } else {
            unit.touch_mask &= static_cast<uint16_t>(~(1u << slot));
        }
        bridge::BridgeAction a;
        a.device_id = unit.device_id;
        a.gesture_id = unit.strip_gesture_ids[slot];
        a.source = bridge::ActionSource::DeviceInput;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.target_mode = bridge::TargetMode::BankSlot;
        a.bank_slot_index = slot;
        a.param = bridge::ControlParam::FaderTouch;
        a.bool_val = pressed;
        a.capacitive_touch = true;
        out_actions.push_back(std::move(a));
        if (!pressed) unit.strip_gesture_ids[slot] = 0;
        return;
    }

    // Remaining buttons act on press only
    if (!pressed) return;

    // 4b. Strip Rec / Solo / Mute / Select / V-Pot Push
    if (note < 0x28u) {
        const uint8_t slot = static_cast<uint8_t>(note & 0x07u);
        bridge::BridgeAction a;
        a.device_id = unit.device_id;
        a.source = bridge::ActionSource::DeviceInput;
        a.target_mode = bridge::TargetMode::BankSlot;
        a.bank_slot_index = slot;
        if (note < 0x08u) {
            unit.rec_state[slot] = !unit.rec_state[slot];
            a.op_kind = bridge::ActionOpKind::Toggle;
            a.param = bridge::ControlParam::RecordArm;
            a.bool_val = unit.rec_state[slot];
        } else if (note < 0x10u) {
            unit.solo_state[slot] = !unit.solo_state[slot];
            a.op_kind = bridge::ActionOpKind::Toggle;
            a.param = bridge::ControlParam::Solo;
            a.bool_val = unit.solo_state[slot];
        } else if (note < 0x18u) {
            unit.mute_state[slot] = !unit.mute_state[slot];
            a.op_kind = bridge::ActionOpKind::Toggle;
            a.param = bridge::ControlParam::Mute;
            a.bool_val = unit.mute_state[slot];
        } else if (note < 0x20u) {
            unit.select_state[slot] = !unit.select_state[slot];
            a.op_kind = bridge::ActionOpKind::Toggle;
            a.param = bridge::ControlParam::Select;
            a.bool_val = true;
        } else {
            // V-Pot Push: center Pan in Pan mode, toggle Plugin A bypass in Plugin mode
            if (unit.vpot_mode == VPotMode::Plugin) {
                a.op_kind = bridge::ActionOpKind::Toggle;
                a.param = bridge::ControlParam::PluginBypass;
                a.sub_slot_index = 0;
            } else {
                unit.pan_norm[slot] = 0.0f;
                a.op_kind = bridge::ActionOpKind::SetValue;
                a.param = bridge::ControlParam::Pan;
                a.axes.push_back({"v", 0.0f, true});
            }
        }
        out_actions.push_back(std::move(a));
        return;
    }

    // 4c. V-Pot Assign Modes & Flip
    if (note == mcu::NOTE_ASSIGN_PAN) { unit.vpot_mode = VPotMode::Pan; send_assign_leds(unit); return; }
    if (note == mcu::NOTE_ASSIGN_SEND) { unit.vpot_mode = VPotMode::Send; send_assign_leds(unit); return; }
    if (note == mcu::NOTE_ASSIGN_PLUGIN || note == mcu::NOTE_ASSIGN_EQ) {
        unit.vpot_mode = VPotMode::Plugin;
        send_assign_leds(unit);
        return;
    }
    if (note == mcu::NOTE_FLIP) {
        collect_release_all_touches_locked(unit, out_actions);
        unit.flip = !unit.flip;
        send_assign_leds(unit);
        // Re-sync faders & V-Pot rings to reflect flipped state immediately!
        bridge::BridgeAction sync;
        sync.device_id = unit.device_id;
        sync.source = bridge::ActionSource::DeviceInput;
        sync.op_kind = bridge::ActionOpKind::Momentary;
        sync.target_mode = bridge::TargetMode::BridgeSystem;
        sync.param = bridge::ControlParam::RequestSync;
        sync.int_val = 1;
        out_actions.push_back(std::move(sync));
        return;
    }

    // 4d. Bank & Channel Nudge (force-release active touches + clear LCD diff cache so screen always redraws!)
    if (note == mcu::NOTE_BANK_LEFT || note == mcu::NOTE_BANK_RIGHT ||
        note == mcu::NOTE_CHAN_LEFT || note == mcu::NOTE_CHAN_RIGHT) {
        collect_release_all_touches_locked(unit, out_actions);
        unit.last_sent_row0.clear();
        unit.last_sent_row1.clear();
        bridge::BridgeAction a;
        a.device_id = unit.device_id;
        a.source = bridge::ActionSource::DeviceInput;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.target_mode = bridge::TargetMode::BridgeSystem;
        if (note == mcu::NOTE_BANK_LEFT) a.param = bridge::ControlParam::BankPrev;
        else if (note == mcu::NOTE_BANK_RIGHT) a.param = bridge::ControlParam::BankNext;
        else if (note == mcu::NOTE_CHAN_LEFT) a.param = bridge::ControlParam::NudgePrev;
        else a.param = bridge::ControlParam::NudgeNext;
        out_actions.push_back(std::move(a));
        return;
    }

    // 4e. Automation modes (applied to SelectedTrack)
    if (note == mcu::NOTE_AUTO_READ || note == mcu::NOTE_AUTO_WRITE ||
        note == mcu::NOTE_AUTO_TOUCH || note == mcu::NOTE_AUTO_LATCH) {
        bridge::BridgeAction a;
        a.device_id = unit.device_id;
        a.source = bridge::ActionSource::DeviceInput;
        a.op_kind = bridge::ActionOpKind::SetValue;
        a.target_mode = bridge::TargetMode::SelectedTrack;
        a.param = bridge::ControlParam::AutomationMode;
        if (note == mcu::NOTE_AUTO_READ) a.text_val = "Read";
        else if (note == mcu::NOTE_AUTO_WRITE) a.text_val = "Write";
        else if (note == mcu::NOTE_AUTO_TOUCH) a.text_val = "Touch";
        else a.text_val = "Latch";
        out_actions.push_back(std::move(a));
        return;
    }

    // 4f. Transport
    if (note == mcu::NOTE_PLAY || note == mcu::NOTE_STOP || note == mcu::NOTE_RECORD || note == mcu::NOTE_CYCLE) {
        bridge::BridgeAction a;
        a.device_id = unit.device_id;
        a.source = bridge::ActionSource::DeviceInput;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.target_mode = bridge::TargetMode::GlobalTransport;
        a.bool_val = true;
        if (note == mcu::NOTE_PLAY) a.param = bridge::ControlParam::TransportPlay;
        else if (note == mcu::NOTE_STOP) a.param = bridge::ControlParam::TransportStop;
        else if (note == mcu::NOTE_RECORD) a.param = bridge::ControlParam::TransportRecord;
        else a.param = bridge::ControlParam::TransportLoop;
        out_actions.push_back(std::move(a));
        return;
    }

    // 4g. Soft Keys (F1..F8, Save, Undo, or any custom note configured in the profile!)
    auto skit = unit.soft_key_commands.find(note);
    if (skit != unit.soft_key_commands.end() && !skit->second.empty()) {
        bridge::BridgeAction a;
        a.device_id = unit.device_id;
        a.source = bridge::ActionSource::DeviceInput;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.target_mode = bridge::TargetMode::BridgeSystem;
        a.param = bridge::ControlParam::GlobalCommand;
        a.text_val = skit->second;
        out_actions.push_back(std::move(a));
        return;
    }
}

void MidiMcuAdapter::on_bridge_action(const std::string& port_name, const bridge::BridgeAction& act) {
    if (!midi_ || !running_.load()) return;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = units_.find(port_name);
    if (it == units_.end()) return;
    auto& unit = *it->second;

    if (act.target_mode == bridge::TargetMode::BridgeSystem && act.param == bridge::ControlParam::BankOffset) {
        // Force fresh LCD redraw on every full snapshot / bank sync (ensures newly connected / layer-switched UF8s redraw!)
        unit.last_sent_row0.clear();
        unit.last_sent_row1.clear();
        return;
    }

    if (act.target_mode == bridge::TargetMode::GlobalTransport) {
        uint8_t note = 0;
        if (act.param == bridge::ControlParam::TransportPlay) note = mcu::NOTE_PLAY;
        else if (act.param == bridge::ControlParam::TransportStop) note = mcu::NOTE_STOP;
        else if (act.param == bridge::ControlParam::TransportRecord) note = mcu::NOTE_RECORD;
        else if (act.param == bridge::ControlParam::TransportLoop) note = mcu::NOTE_CYCLE;
        if (note != 0) midi_->send_short(port_name, 0x90, note, act.bool_val ? 0x7Fu : 0x00u);
        return;
    }

    if (act.target_mode != bridge::TargetMode::BankSlot || act.bank_slot_index >= 8u) return;
    const uint8_t ch = static_cast<uint8_t>(act.bank_slot_index);

    switch (act.param) {
        case bridge::ControlParam::Fader: {
            if (!act.axes.empty()) {
                unit.strip_available[ch] = act.axes[0].available;
                unit.fader_norm[ch] = act.axes[0].value;
                if (!unit.flip) {
                    if (!(unit.touch_mask & (1u << ch))) {
                        auto [lsb, msb] = mcu::norm_to_pitch_bend(act.axes[0].value);
                        midi_->send_short(port_name, static_cast<uint8_t>(0xE0u | ch), lsb, msb);
                    }
                } else {
                    uint8_t ring = act.axes[0].available
                        ? mcu::encode_vpot_led_ring(act.axes[0].value, mcu::VPotRingMode::WrapFill, false)
                        : 0x00u;
                    midi_->send_short(port_name, 0xB0, static_cast<uint8_t>(mcu::CC_VPOT_RING_BASE + ch), ring);
                }
            }
            std::string ftxt = act.text_val;
            if (ftxt.size() > 7 && ftxt.size() >= 3 && ftxt.compare(ftxt.size() - 3, 3, " dB") == 0) {
                ftxt.erase(ftxt.size() - 3, 1);  // "-28.9 dB" -> "-28.9dB" (fits 7-char MCU LCD cleanly!)
            }
            unit.lcd_row1[ch] = mcu::format_mcu_cell_7(ftxt);
            flush_lcd_if_changed(unit, 1);
            break;
        }
        case bridge::ControlParam::Pan: {
            if (!act.axes.empty()) {
                unit.pan_norm[ch] = act.axes[0].value;
                float norm01 = std::clamp((act.axes[0].value + 1.0f) * 0.5f, 0.0f, 1.0f);
                if (!unit.flip) {
                    uint8_t ring = 0x00u;
                    if (act.axes[0].available) {
                        bool center = std::fabs(act.axes[0].value) < 0.04f;
                        ring = mcu::encode_vpot_led_ring(norm01, mcu::VPotRingMode::BoostCut, center);
                    }
                    midi_->send_short(port_name, 0xB0, static_cast<uint8_t>(mcu::CC_VPOT_RING_BASE + ch), ring);
                } else if (!(unit.touch_mask & (1u << ch))) {
                    auto [lsb, msb] = mcu::norm_to_pitch_bend(act.axes[0].available ? norm01 : 0.0f);
                    midi_->send_short(port_name, static_cast<uint8_t>(0xE0u | ch), lsb, msb);
                }
            }
            // Snapshot carries Track Name in Pan's text_val!
            if (!act.text_val.empty() || (!act.axes.empty() && !act.axes[0].available)) {
                std::string fb = (!act.axes.empty() && act.axes[0].available) ? ("T" + std::to_string(ch + 1)) : "";
                unit.lcd_row0[ch] = mcu::format_mcu_cell_7(act.text_val, fb);
                flush_lcd_if_changed(unit, 0);
            }
            break;
        }
        case bridge::ControlParam::Mute: {
            unit.mute_state[ch] = act.bool_val;
            midi_->send_short(port_name, 0x90, static_cast<uint8_t>(mcu::NOTE_MUTE_BASE + ch), act.bool_val ? 0x7Fu : 0x00u);
            if (unit.color_sysex_72 && !act.text_val.empty()) {
                uint8_t c8 = mcu::hex_color_to_mcu8(act.text_val);
                if (unit.strip_colors[ch] != c8) {
                    unit.strip_colors[ch] = c8;
                    auto csyx = mcu::build_color_sysex_72(unit.sysex_dev_id, unit.strip_colors);
                    midi_->send_bytes(port_name, csyx.data(), csyx.size());
                }
            }
            break;
        }
        case bridge::ControlParam::Solo:
            unit.solo_state[ch] = act.bool_val;
            midi_->send_short(port_name, 0x90, static_cast<uint8_t>(mcu::NOTE_SOLO_BASE + ch), act.bool_val ? 0x7Fu : 0x00u);
            break;
        case bridge::ControlParam::Select:
            unit.select_state[ch] = act.bool_val;
            midi_->send_short(port_name, 0x90, static_cast<uint8_t>(mcu::NOTE_SELECT_BASE + ch), act.bool_val ? 0x7Fu : 0x00u);
            break;
        case bridge::ControlParam::RecordArm:
            unit.rec_state[ch] = act.bool_val;
            midi_->send_short(port_name, 0x90, static_cast<uint8_t>(mcu::NOTE_REC_BASE + ch), act.bool_val ? 0x7Fu : 0x00u);
            break;
        case bridge::ControlParam::TrackColor:
            if (unit.color_sysex_72 && !act.text_val.empty()) {
                uint8_t c8 = mcu::hex_color_to_mcu8(act.text_val);
                if (unit.strip_colors[ch] != c8) {
                    unit.strip_colors[ch] = c8;
                    auto csyx = mcu::build_color_sysex_72(unit.sysex_dev_id, unit.strip_colors);
                    midi_->send_bytes(port_name, csyx.data(), csyx.size());
                }
            }
            break;
        case bridge::ControlParam::MeterMain: {
            float v = (!act.axes.empty() && act.meter_avail != core::MeterAvailability::Unavailable)
                          ? act.axes[0].value
                          : -1.0f;
            if (v < 0.0f) {
                midi_->send_short2(port_name, 0xD0, mcu::encode_meter_clear_clip(ch));
                midi_->send_short2(port_name, 0xD0, mcu::encode_meter_aftertouch(ch, -1.0f, false));
            } else {
                bool clip = (v >= 0.99f);
                uint8_t at = mcu::encode_meter_aftertouch(ch, v, clip);
                midi_->send_short2(port_name, 0xD0, at);
            }
            break;
        }
        default:
            break;
    }
}

}  // namespace opendof::adapters
