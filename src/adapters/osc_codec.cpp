#include "adapters/osc_codec.hpp"
#include "core/wire.hpp"

#include <algorithm>
#include <cstring>
#include <sstream>

namespace opendof::adapters {
namespace {

void append_osc_string(std::vector<uint8_t>& out, const std::string& s) {
    out.insert(out.end(), s.begin(), s.end());
    out.push_back(0);
    while ((out.size() % 4) != 0) out.push_back(0);
}

std::optional<std::string> read_osc_string(const uint8_t* data, size_t len, size_t& off) {
    if (off >= len) return std::nullopt;
    size_t start = off;
    while (off < len && data[off] != 0) ++off;
    if (off >= len) return std::nullopt;
    std::string s(reinterpret_cast<const char*>(data + start), off - start);
    ++off;
    while ((off % 4) != 0 && off < len) ++off;
    return s;
}

float arg_as_float(const OscArg& a) {
    if (std::holds_alternative<float>(a)) return std::get<float>(a);
    if (std::holds_alternative<int32_t>(a)) return static_cast<float>(std::get<int32_t>(a));
    return 0.0f;
}

int32_t arg_as_int(const OscArg& a) {
    if (std::holds_alternative<int32_t>(a)) return std::get<int32_t>(a);
    if (std::holds_alternative<float>(a)) return static_cast<int32_t>(std::get<float>(a));
    if (std::holds_alternative<std::string>(a)) {
        try { return static_cast<int32_t>(std::stoi(std::get<std::string>(a))); } catch (...) {}
    }
    return 0;
}

std::string arg_as_string(const OscArg& a) {
    if (std::holds_alternative<std::string>(a)) return std::get<std::string>(a);
    if (std::holds_alternative<int32_t>(a)) return std::to_string(std::get<int32_t>(a));
    if (std::holds_alternative<float>(a)) return std::to_string(std::get<float>(a));
    return "";
}

std::optional<uint32_t> parse_sub_slot_0based(const std::string& tok) {
    if (tok.size() == 1) {
        char c = tok[0];
        if (c >= 'a' && c <= 'j') return static_cast<uint32_t>(c - 'a');
        if (c >= 'A' && c <= 'J') return static_cast<uint32_t>(c - 'A');
    }
    try {
        int v = std::stoi(tok);
        if (v >= 1 && v <= 10) return static_cast<uint32_t>(v - 1);
    } catch (...) {}
    return std::nullopt;
}

std::string json_escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out.push_back(c);
    }
    return out;
}

}  // namespace

std::vector<uint8_t> encode_osc(const OscMessage& msg) {
    std::vector<uint8_t> out;
    append_osc_string(out, msg.address);
    std::string tags = ",";
    for (const auto& a : msg.args) {
        if (std::holds_alternative<int32_t>(a)) tags.push_back('i');
        else if (std::holds_alternative<float>(a)) tags.push_back('f');
        else tags.push_back('s');
    }
    append_osc_string(out, tags);
    for (const auto& a : msg.args) {
        if (std::holds_alternative<int32_t>(a)) {
            core::wire::append_i32_be(out, std::get<int32_t>(a));
        } else if (std::holds_alternative<float>(a)) {
            float f = std::get<float>(a);
            uint32_t u = 0;
            std::memcpy(&u, &f, 4);
            core::wire::append_u32_be(out, u);
        } else {
            append_osc_string(out, std::get<std::string>(a));
        }
    }
    return out;
}

std::optional<OscMessage> decode_osc(const uint8_t* data, size_t len) {
    if (!data || len < 4 || data[0] != '/') return std::nullopt;
    size_t off = 0;
    auto addr = read_osc_string(data, len, off);
    if (!addr || addr->empty()) return std::nullopt;
    auto tags = read_osc_string(data, len, off);
    if (!tags || tags->empty() || (*tags)[0] != ',') return std::nullopt;

    OscMessage msg;
    msg.address = *addr;
    for (size_t i = 1; i < tags->size(); ++i) {
        char t = (*tags)[i];
        if (t == 'i') {
            if (off + 4 > len) return std::nullopt;
            msg.args.emplace_back(core::wire::read_i32_be(data + off));
            off += 4;
        } else if (t == 'f') {
            if (off + 4 > len) return std::nullopt;
            msg.args.emplace_back(core::wire::read_f32_be(data + off));
            off += 4;
        } else if (t == 's') {
            auto s = read_osc_string(data, len, off);
            if (!s) return std::nullopt;
            msg.args.emplace_back(std::move(*s));
        } else if (t == 'T') {
            msg.args.emplace_back(int32_t{1});
        } else if (t == 'F') {
            msg.args.emplace_back(int32_t{0});
        } else {
            return std::nullopt;
        }
    }
    return msg;
}

std::string osc_to_json(const OscMessage& msg) {
    std::ostringstream oss;
    oss << "{\"addr\":\"" << json_escape(msg.address) << "\",\"args\":[";
    for (size_t i = 0; i < msg.args.size(); ++i) {
        if (i > 0) oss << ",";
        const auto& a = msg.args[i];
        if (std::holds_alternative<int32_t>(a)) oss << std::get<int32_t>(a);
        else if (std::holds_alternative<float>(a)) oss << std::get<float>(a);
        else oss << "\"" << json_escape(std::get<std::string>(a)) << "\"";
    }
    oss << "]}";
    return oss.str();
}

std::optional<OscMessage> json_to_osc(const std::string& json) {
    // Lightweight parser for `{"addr":"/...", "args":[...]}` sent by Web test mixer.
    auto addr_key = json.find("\"addr\"");
    if (addr_key == std::string::npos) return std::nullopt;
    auto q1 = json.find('\"', json.find(':', addr_key));
    if (q1 == std::string::npos) return std::nullopt;
    auto q2 = json.find('\"', q1 + 1);
    if (q2 == std::string::npos) return std::nullopt;

    OscMessage msg;
    msg.address = json.substr(q1 + 1, q2 - q1 - 1);

    auto args_key = json.find("\"args\"");
    if (args_key == std::string::npos) return msg;
    auto lb = json.find('[', args_key);
    auto rb = json.find(']', lb == std::string::npos ? 0 : lb);
    if (lb == std::string::npos || rb == std::string::npos || rb <= lb) return msg;

    std::string inner = json.substr(lb + 1, rb - lb - 1);
    size_t p = 0;
    while (p < inner.size()) {
        while (p < inner.size() && (inner[p] == ' ' || inner[p] == ',' || inner[p] == '\t')) ++p;
        if (p >= inner.size()) break;
        if (inner[p] == '\"') {
            size_t e = inner.find('\"', p + 1);
            if (e == std::string::npos) break;
            msg.args.emplace_back(inner.substr(p + 1, e - p - 1));
            p = e + 1;
        } else {
            size_t e = p;
            while (e < inner.size() && inner[e] != ',' && inner[e] != ' ') ++e;
            std::string tok = inner.substr(p, e - p);
            if (tok == "true") {
                msg.args.emplace_back(int32_t{1});
            } else if (tok == "false") {
                msg.args.emplace_back(int32_t{0});
            } else if (tok.find('.') != std::string::npos) {
                try { msg.args.emplace_back(std::stof(tok)); } catch (...) {}
            } else {
                try { msg.args.emplace_back(static_cast<int32_t>(std::stoi(tok))); } catch (...) {}
            }
            p = e;
        }
    }
    return msg;
}

std::optional<bridge::BridgeAction> osc_to_bridge_action(
    const OscMessage& msg, const std::string& device_id, uint64_t gesture_id) {
    bridge::BridgeAction a;
    a.device_id = device_id;
    a.gesture_id = gesture_id;
    a.source = bridge::ActionSource::DeviceInput;

    const std::string& addr = msg.address;
    if (addr == "/sync") {
        a.target_mode = bridge::TargetMode::BridgeSystem;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.param = bridge::ControlParam::RequestSync;
        return a;
    }
    if (addr == "/bank/prev") {
        a.target_mode = bridge::TargetMode::BridgeSystem;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.param = bridge::ControlParam::BankPrev;
        return a;
    }
    if (addr == "/bank/next") {
        a.target_mode = bridge::TargetMode::BridgeSystem;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.param = bridge::ControlParam::BankNext;
        return a;
    }
    if (addr == "/bank/nudge_prev" || addr == "/nudge/prev") {
        a.target_mode = bridge::TargetMode::BridgeSystem;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.param = bridge::ControlParam::NudgePrev;
        return a;
    }
    if (addr == "/bank/nudge_next" || addr == "/nudge/next") {
        a.target_mode = bridge::TargetMode::BridgeSystem;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.param = bridge::ControlParam::NudgeNext;
        return a;
    }
    if (addr == "/bank/offset" && !msg.args.empty()) {
        a.target_mode = bridge::TargetMode::BridgeSystem;
        a.op_kind = bridge::ActionOpKind::SetValue;
        a.param = bridge::ControlParam::BankOffset;
        a.int_val = arg_as_int(msg.args[0]);
        return a;
    }
    if (addr == "/bank/link_pt" && !msg.args.empty()) {
        a.target_mode = bridge::TargetMode::BridgeSystem;
        a.op_kind = bridge::ActionOpKind::SetValue;
        a.param = bridge::ControlParam::BankLinkPt;
        a.bool_val = arg_as_float(msg.args[0]) > 0.5f;
        return a;
    }
    if (addr == "/transport/play" || addr == "/transport/stop" ||
        addr == "/transport/record" || addr == "/transport/loop") {
        a.target_mode = bridge::TargetMode::GlobalTransport;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.bool_val = msg.args.empty() ? true : (arg_as_float(msg.args[0]) > 0.5f);
        if (addr == "/transport/play") a.param = bridge::ControlParam::TransportPlay;
        else if (addr == "/transport/stop") a.param = bridge::ControlParam::TransportStop;
        else if (addr == "/transport/record") a.param = bridge::ControlParam::TransportRecord;
        else a.param = bridge::ControlParam::TransportLoop;
        return a;
    }
    if (addr == "/cmd/exec" && !msg.args.empty()) {
        a.target_mode = bridge::TargetMode::GlobalTransport;
        a.op_kind = bridge::ActionOpKind::Momentary;
        a.param = bridge::ControlParam::GlobalCommand;
        a.text_val = arg_as_string(msg.args[0]);
        return a;
    }
    if (addr == "/selected/pan3d/xyz" && msg.args.size() >= 3) {
        a.target_mode = bridge::TargetMode::SelectedTrack;
        a.op_kind = bridge::ActionOpKind::SetValue;
        a.param = bridge::ControlParam::Pan3D;
        a.axes.push_back({"x", arg_as_float(msg.args[0]), true});
        a.axes.push_back({"y", arg_as_float(msg.args[1]), true});
        a.axes.push_back({"z", arg_as_float(msg.args[2]), true});
        return a;
    }
    if (addr.rfind("/selected/plugin/", 0) == 0) {
        size_t s2 = addr.find('/', 17);
        if (s2 != std::string::npos) {
            auto slot_opt = parse_sub_slot_0based(addr.substr(17, s2 - 17));
            if (slot_opt.has_value()) {
                std::string act = addr.substr(s2 + 1);
                a.target_mode = bridge::TargetMode::SelectedTrack;
                a.sub_slot_index = *slot_opt;
                if (act == "bypass") {
                    a.op_kind = bridge::ActionOpKind::Toggle;
                    a.param = bridge::ControlParam::PluginBypass;
                    return a;
                }
                if (act == "window" && !msg.args.empty()) {
                    a.op_kind = bridge::ActionOpKind::SetValue;
                    a.param = bridge::ControlParam::PluginWindow;
                    a.bool_val = arg_as_float(msg.args[0]) > 0.5f;
                    return a;
                }
                if (act == "param" && msg.args.size() >= 2) {
                    a.op_kind = bridge::ActionOpKind::RelativeDelta;
                    a.param = bridge::ControlParam::PluginParamDelta;
                    a.text_val = arg_as_string(msg.args[0]);
                    a.int_val = arg_as_int(msg.args[1]);
                    return a;
                }
            }
        }
    }
    if (addr.rfind("/strip/", 0) == 0) {
        size_t s2 = addr.find('/', 7);
        if (s2 == std::string::npos) return std::nullopt;
        int strip_1based = 0;
        try { strip_1based = std::stoi(addr.substr(7, s2 - 7)); } catch (...) { return std::nullopt; }
        if (strip_1based < 1) return std::nullopt;
        std::string sub = addr.substr(s2 + 1);
        a.target_mode = bridge::TargetMode::BankSlot;
        a.bank_slot_index = static_cast<uint32_t>(strip_1based - 1);

        if (sub == "auto_mode" && !msg.args.empty()) {
            a.op_kind = bridge::ActionOpKind::SetValue;
            a.param = bridge::ControlParam::AutomationMode;
            a.text_val = arg_as_string(msg.args[0]);
            return a;
        }
        if (sub.rfind("plugin/", 0) == 0) {
            size_t ps = sub.find('/', 7);
            if (ps != std::string::npos) {
                auto slot_opt = parse_sub_slot_0based(sub.substr(7, ps - 7));
                if (slot_opt.has_value()) {
                    std::string act = sub.substr(ps + 1);
                    a.sub_slot_index = *slot_opt;
                    if (act == "bypass") {
                        a.op_kind = bridge::ActionOpKind::Toggle;
                        a.param = bridge::ControlParam::PluginBypass;
                        return a;
                    }
                    if (act == "window" && !msg.args.empty()) {
                        a.op_kind = bridge::ActionOpKind::SetValue;
                        a.param = bridge::ControlParam::PluginWindow;
                        a.bool_val = arg_as_float(msg.args[0]) > 0.5f;
                        return a;
                    }
                    if (act == "param" && msg.args.size() >= 2) {
                        a.op_kind = bridge::ActionOpKind::RelativeDelta;
                        a.param = bridge::ControlParam::PluginParamDelta;
                        a.text_val = arg_as_string(msg.args[0]);
                        a.int_val = arg_as_int(msg.args[1]);
                        return a;
                    }
                }
            }
        }
        if (sub.rfind("send/", 0) == 0) {
            size_t ss = sub.find('/', 5);
            if (ss != std::string::npos) {
                auto slot_opt = parse_sub_slot_0based(sub.substr(5, ss - 5));
                if (slot_opt.has_value() && sub.substr(ss + 1) == "level" && !msg.args.empty()) {
                    a.op_kind = bridge::ActionOpKind::RelativeDelta;
                    a.param = bridge::ControlParam::SendLevelDelta;
                    a.sub_slot_index = *slot_opt;
                    a.int_val = arg_as_int(msg.args[0]);
                    return a;
                }
            }
        }

        if (sub == "fader" && !msg.args.empty()) {
            a.op_kind = bridge::ActionOpKind::SetValue;
            a.param = bridge::ControlParam::Fader;
            a.axes.push_back({"v", arg_as_float(msg.args[0]), true});
            return a;
        }
        if (sub == "touch" && !msg.args.empty()) {
            a.op_kind = bridge::ActionOpKind::SetValue;
            a.param = bridge::ControlParam::FaderTouch;
            a.bool_val = arg_as_float(msg.args[0]) > 0.5f;
            return a;
        }
        if (sub == "pan" && !msg.args.empty()) {
            a.op_kind = bridge::ActionOpKind::SetValue;
            a.param = bridge::ControlParam::Pan;
            a.axes.push_back({"v", arg_as_float(msg.args[0]), true});
            return a;
        }
        if ((sub == "mute" || sub == "solo" || sub == "select" || sub == "rec") && !msg.args.empty()) {
            a.op_kind = bridge::ActionOpKind::SetValue;
            a.bool_val = arg_as_float(msg.args[0]) > 0.5f;
            if (sub == "mute") a.param = bridge::ControlParam::Mute;
            else if (sub == "solo") a.param = bridge::ControlParam::Solo;
            else if (sub == "select") a.param = bridge::ControlParam::Select;
            else a.param = bridge::ControlParam::RecordArm;
            return a;
        }
    }
    return std::nullopt;
}

std::vector<OscMessage> bridge_action_to_osc(const bridge::BridgeAction& action) {
    std::vector<OscMessage> out;
    const std::string sp = "/strip/" + std::to_string(action.bank_slot_index + 1);
    switch (action.param) {
        case bridge::ControlParam::HostState:
            out.push_back({"/bridge/state", {action.text_val}});
            break;
        case bridge::ControlParam::BankOffset:
            out.push_back({"/bank/offset", {action.int_val}});
            break;
        case bridge::ControlParam::BankLinkPt:
            out.push_back({"/bank/link_pt", {int32_t{action.bool_val ? 1 : 0}}});
            break;
        case bridge::ControlParam::Fader:
            if (!action.axes.empty()) out.push_back({sp + "/fader", {action.axes[0].value}});
            if (!action.text_val.empty() || (!action.axes.empty() && !action.axes[0].available)) {
                out.push_back({sp + "/fader/text", {action.text_val}});
            }
            break;
        case bridge::ControlParam::Pan:
            if (!action.axes.empty()) out.push_back({sp + "/pan", {action.axes[0].value}});
            if (!action.text_val.empty() || (!action.axes.empty() && !action.axes[0].available)) {
                out.push_back({sp + "/name", {action.text_val}});
            }
            break;
        case bridge::ControlParam::Mute:
            out.push_back({sp + "/mute", {int32_t{action.bool_val ? 1 : 0}}});
            if (!action.text_val.empty()) out.push_back({sp + "/color", {action.text_val}});
            break;
        case bridge::ControlParam::Solo:
            out.push_back({sp + "/solo", {int32_t{action.bool_val ? 1 : 0}}});
            break;
        case bridge::ControlParam::Select:
            out.push_back({sp + "/select", {int32_t{action.bool_val ? 1 : 0}}});
            break;
        case bridge::ControlParam::RecordArm:
            out.push_back({sp + "/rec", {int32_t{action.bool_val ? 1 : 0}}});
            break;
        case bridge::ControlParam::MeterMain: {
            float v = (!action.axes.empty() && action.meter_avail != core::MeterAvailability::Unavailable)
                          ? action.axes[0].value
                          : -1.0f;
            out.push_back({sp + "/meter", {v}});
            break;
        }
        case bridge::ControlParam::MeterGR: {
            float v = (!action.axes.empty() && action.meter_avail != core::MeterAvailability::Unavailable)
                          ? action.axes[0].value
                          : -1.0f;
            out.push_back({sp + "/meter/gr", {v}});
            break;
        }
        case bridge::ControlParam::TransportPlay:
            out.push_back({"/transport/play", {int32_t{action.bool_val ? 1 : 0}}});
            break;
        case bridge::ControlParam::TransportStop:
            out.push_back({"/transport/stop", {int32_t{action.bool_val ? 1 : 0}}});
            break;
        case bridge::ControlParam::TransportRecord:
            out.push_back({"/transport/record", {int32_t{action.bool_val ? 1 : 0}}});
            break;
        case bridge::ControlParam::TransportLoop:
            out.push_back({"/transport/loop", {int32_t{action.bool_val ? 1 : 0}}});
            break;
        case bridge::ControlParam::PanParamNotify:
            out.push_back({"/panner/param", {
                static_cast<int32_t>(action.bank_slot_index),
                action.text_val,
                action.int_val,
                static_cast<int32_t>(action.sub_slot_index),
                action.extra_text
            }});
            break;
        case bridge::ControlParam::DawFocusNotify:
            out.push_back({"/panner/focus", {action.int_val, action.text_val}});
            break;
        case bridge::ControlParam::TracksUpdatedNotify:
            out.push_back({"/panner/tracks_updated", {action.int_val}});
            break;
        case bridge::ControlParam::DeviceIdentityNotify:
            out.push_back({"/bridge/self", {
                action.text_val,
                static_cast<int32_t>(action.bank_slot_index),
                static_cast<int32_t>(action.sub_slot_index),
                action.int_val
            }});
            break;
        default:
            break;
    }
    return out;
}

}  // namespace opendof::adapters
