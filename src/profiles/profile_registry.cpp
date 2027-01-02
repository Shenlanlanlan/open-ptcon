#include "profiles/profile_registry.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>

namespace opendof::profiles {

namespace {

std::string to_lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::optional<std::string> read_text_file(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

float osc_arg_float(const adapters::OscArg& a, float fb = 0.0f) {
    if (auto* f = std::get_if<float>(&a)) return *f;
    if (auto* i = std::get_if<int32_t>(&a)) return static_cast<float>(*i);
    if (auto* s = std::get_if<std::string>(&a)) {
        try { return std::stof(*s); } catch (...) {}
    }
    return fb;
}

int32_t osc_arg_int(const adapters::OscArg& a, int32_t fb = 0) {
    if (auto* i = std::get_if<int32_t>(&a)) return *i;
    if (auto* f = std::get_if<float>(&a)) return static_cast<int32_t>(std::lround(*f));
    if (auto* s = std::get_if<std::string>(&a)) {
        try { return static_cast<int32_t>(std::stoi(*s)); } catch (...) {}
    }
    return fb;
}

std::string osc_arg_str(const adapters::OscArg& a) {
    if (auto* s = std::get_if<std::string>(&a)) return *s;
    if (auto* i = std::get_if<int32_t>(&a)) return std::to_string(*i);
    if (auto* f = std::get_if<float>(&a)) return std::to_string(*f);
    return "";
}

struct PatternMatch {
    bool matched{false};
    std::optional<uint32_t> bank_slot_0based;
    std::optional<uint32_t> sub_slot_0based;
};

// Matches OSC address against patterns containing {n} (1-based), {n0} (0-based), and/or {slot} (a..j or 1..10).
// Supports placeholders both as standalone segments ("/strip/{n}/fader") and inline ("/1/fader{n}").
PatternMatch match_osc_pattern(const std::string& pattern, const std::string& addr) {
    PatternMatch res;
    size_t pi = 0;
    size_t ai = 0;
    while (pi < pattern.size()) {
        if (pattern[pi] == '{') {
            auto close = pattern.find('}', pi + 1);
            if (close == std::string::npos) return {};
            std::string ph = pattern.substr(pi + 1, close - pi - 1);
            pi = close + 1;

            // Determine delimiter character after placeholder (or end of string)
            char next_lit = (pi < pattern.size()) ? pattern[pi] : '\0';
            if (ph == "n" || ph == "n0") {
                size_t start = ai;
                while (ai < addr.size() && std::isdigit(static_cast<unsigned char>(addr[ai]))) ++ai;
                if (ai == start) return {};
                int val = 0;
                try { val = std::stoi(addr.substr(start, ai - start)); } catch (...) { return {}; }
                if (ph == "n") {
                    if (val < 1 || val > 256) return {};
                    res.bank_slot_0based = static_cast<uint32_t>(val - 1);
                } else {
                    if (val < 0 || val > 255) return {};
                    res.bank_slot_0based = static_cast<uint32_t>(val);
                }
            } else if (ph == "slot") {
                size_t start = ai;
                while (ai < addr.size() && addr[ai] != '/' && addr[ai] != next_lit) ++ai;
                if (ai == start) return {};
                std::string tok = to_lower_copy(addr.substr(start, ai - start));
                if (tok.size() == 1 && tok[0] >= 'a' && tok[0] <= 'j') {
                    res.sub_slot_0based = static_cast<uint32_t>(tok[0] - 'a');
                } else {
                    try {
                        int sv = std::stoi(tok);
                        if (sv < 1 || sv > 10) return {};
                        res.sub_slot_0based = static_cast<uint32_t>(sv - 1);
                    } catch (...) {
                        return {};
                    }
                }
            } else {
                return {};
            }
        } else {
            if (ai >= addr.size() || addr[ai] != pattern[pi]) return {};
            ++pi;
            ++ai;
        }
    }
    if (ai != addr.size()) return {};
    res.matched = true;
    return res;
}

std::string expand_osc_pattern(const std::string& pattern,
                               std::optional<uint32_t> bank_slot_0based,
                               std::optional<uint32_t> sub_slot_0based) {
    std::string out;
    out.reserve(pattern.size() + 8);
    size_t i = 0;
    while (i < pattern.size()) {
        if (pattern[i] == '{') {
            auto close = pattern.find('}', i + 1);
            if (close == std::string::npos) break;
            std::string ph = pattern.substr(i + 1, close - i - 1);
            if (ph == "n") {
                out += std::to_string(bank_slot_0based.value_or(0) + 1);
            } else if (ph == "n0") {
                out += std::to_string(bank_slot_0based.value_or(0));
            } else if (ph == "slot") {
                uint32_t s = sub_slot_0based.value_or(0);
                out.push_back(static_cast<char>('a' + std::min<uint32_t>(s, 9u)));
            }
            i = close + 1;
        } else {
            out.push_back(pattern[i++]);
        }
    }
    return out;
}

float scale_inbound(float raw, const ProfileRoute& rt, float canonical_min, float canonical_max) {
    float smin = rt.has_custom_scale ? static_cast<float>(rt.scale_min) : canonical_min;
    float smax = rt.has_custom_scale ? static_cast<float>(rt.scale_max) : canonical_max;
    float norm = (std::fabs(smax - smin) > 1e-6f) ? ((raw - smin) / (smax - smin)) : 0.0f;
    norm = std::clamp(norm, 0.0f, 1.0f);
    if (rt.invert) norm = 1.0f - norm;
    return canonical_min + norm * (canonical_max - canonical_min);
}

float scale_outbound(float canonical, const ProfileRoute& rt, float canonical_min, float canonical_max) {
    float norm = (std::fabs(canonical_max - canonical_min) > 1e-6f)
                     ? ((canonical - canonical_min) / (canonical_max - canonical_min))
                     : 0.0f;
    norm = std::clamp(norm, 0.0f, 1.0f);
    if (rt.invert) norm = 1.0f - norm;
    float smin = rt.has_custom_scale ? static_cast<float>(rt.scale_min) : canonical_min;
    float smax = rt.has_custom_scale ? static_cast<float>(rt.scale_max) : canonical_max;
    return smin + norm * (smax - smin);
}

bool allows_tx(const ProfileRoute& rt) {
    std::string d = to_lower_copy(rt.dir);
    return d == "tx" || d == "both" || d == "in";
}

bool allows_rx(const ProfileRoute& rt) {
    std::string d = to_lower_copy(rt.dir);
    return d == "rx" || d == "both" || d == "out";
}

}  // namespace

ProfileRegistry::ProfileRegistry(std::filesystem::path profiles_dir)
    : profiles_dir_(std::move(profiles_dir)) {
    reload_from_disk();
}

bool ProfileRegistry::is_valid_profile_id(const std::string& id) {
    if (id.empty() || id.size() > 48) return false;
    if (!std::isalnum(static_cast<unsigned char>(id[0]))) return false;
    for (char c : id) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') return false;
    }
    return true;
}

void ProfileRegistry::ensure_builtin_default_locked() {
    if (profiles_.count("default_osc") > 0) {
        profiles_["default_osc"].builtin = true;
        return;
    }
    DeviceProfile p;
    p.api_version = 1;
    p.id = "default_osc";
    p.name = "Standard open-ptcon OSC Surface";
    p.version = "1.0.0";
    p.author = "open-ptcon";
    p.description = "Built-in bidirectional OSC surface (/strip/{n}/..., /bank/..., /selected/..., /transport/...).";
    p.transport = "osc_udp";
    p.default_bank_size = 8;
    p.default_meter_fps = 30;
    p.fallback_default_osc = true;
    p.builtin = true;
    profiles_[p.id] = std::move(p);
}

std::optional<DeviceProfile> ProfileRegistry::parse_profile_objects(
    const JsonValue& manifest_obj,
    const JsonValue& mapping_obj,
    std::string* err_out) {
    if (!manifest_obj.is_object()) {
        if (err_out) *err_out = "manifest must be a JSON object";
        return std::nullopt;
    }
    DeviceProfile prof;
    prof.api_version = static_cast<int>(manifest_obj.get_int("api_version", 1));
    if (prof.api_version != 1) {
        if (err_out) *err_out = "unsupported api_version (expected 1)";
        return std::nullopt;
    }
    prof.id = manifest_obj.get_string("id");
    if (!is_valid_profile_id(prof.id)) {
        if (err_out) *err_out = "invalid profile id (must match ^[A-Za-z0-9][A-Za-z0-9_-]{0,47}$)";
        return std::nullopt;
    }
    prof.name = manifest_obj.get_string("name");
    if (prof.name.empty()) {
        if (err_out) *err_out = "profile name is required";
        return std::nullopt;
    }
    prof.version = manifest_obj.get_string("version", "1.0.0");
    prof.author = manifest_obj.get_string("author", "community");
    prof.description = manifest_obj.get_string("description", "");
    prof.transport = manifest_obj.get_string("transport", "osc_udp");
    prof.fallback_default_osc = manifest_obj.get_bool("fallback_default_osc", true);

    if (const auto* settings = manifest_obj.get("settings"); settings && settings->is_array()) {
        for (const auto& s : *settings->as_array()) {
            if (!s.is_object()) continue;
            ProfileSettingDef def;
            def.key = s.get_string("key");
            def.label = s.get_string("label", def.key);
            def.type = s.get_string("type", "int");
            if (const auto* dv = s.get("default")) {
                if (dv->is_string()) def.default_str = dv->as_string();
                else def.default_num = dv->as_double();
            }
            def.min_val = s.get_double("min", 0.0);
            def.max_val = s.get_double("max", 0.0);
            if (def.key == "bank_size" && def.default_num >= 1.0 && def.default_num <= 64.0) {
                prof.default_bank_size = static_cast<uint32_t>(def.default_num);
            } else if (def.key == "meter_fps" && def.default_num >= 0.0 && def.default_num <= 120.0) {
                prof.default_meter_fps = static_cast<int64_t>(def.default_num);
            }
            prof.settings.push_back(std::move(def));
        }
    }

    // Parse optional MCU transport configuration block (`"mcu": {...}` & `"soft_keys": {...}`)
    const JsonValue* mcu_obj = mapping_obj.is_object() ? mapping_obj.get("mcu") : nullptr;
    if (!mcu_obj) mcu_obj = manifest_obj.get("mcu");
    if (mcu_obj && mcu_obj->is_object()) {
        prof.mcu.port_match = mcu_obj->get_string("port_match", "");
        prof.mcu.sysex_device_id = static_cast<uint8_t>(mcu_obj->get_int("sysex_device_id", 0x14));
        prof.mcu.extender_sysex_device_id = static_cast<uint8_t>(mcu_obj->get_int("extender_sysex_device_id", 0x15));
        prof.mcu.color_sysex_mode = to_lower_copy(mcu_obj->get_string("color_sysex_mode", "none"));
        prof.mcu.has_master_fader = mcu_obj->get_bool("has_master_fader", false);
        prof.mcu.meter_enable_sysex = mcu_obj->get_bool("meter_enable_sysex", true);
        prof.mcu.vertical_meters = mcu_obj->get_bool("vertical_meters", true);
        prof.mcu.default_follow_mode = to_lower_copy(mcu_obj->get_string("default_follow_mode", "linked"));
        prof.mcu.default_bank_group = mcu_obj->get_string("default_bank_group", prof.id);
    }
    const JsonValue* sk_obj = mapping_obj.is_object() ? mapping_obj.get("soft_keys") : nullptr;
    if (!sk_obj) sk_obj = manifest_obj.get("soft_keys");
    if (sk_obj && sk_obj->is_object()) {
        for (const auto& [k, v] : *sk_obj->as_object()) {
            if (!v.is_string()) continue;
            int note = -1;
            std::string kl = to_lower_copy(k);
            if (kl == "f1") note = 0x36;
            else if (kl == "f2") note = 0x37;
            else if (kl == "f3") note = 0x38;
            else if (kl == "f4") note = 0x39;
            else if (kl == "f5") note = 0x3A;
            else if (kl == "f6") note = 0x3B;
            else if (kl == "f7") note = 0x3C;
            else if (kl == "f8") note = 0x3D;
            else if (kl == "save") note = 0x50;
            else if (kl == "undo") note = 0x51;
            else {
                try {
                    note = std::stoi(kl, nullptr, 0);
                } catch (...) {
                    note = -1;
                }
            }
            if (note >= 0 && note <= 127) {
                prof.mcu.soft_key_commands[static_cast<uint8_t>(note)] = v.as_string();
            }
        }
    }

    const JsonValue* routes_val = nullptr;
    if (mapping_obj.is_object()) {
        if (mapping_obj.get("fallback_default_osc") != nullptr) {
            prof.fallback_default_osc = mapping_obj.get_bool("fallback_default_osc", prof.fallback_default_osc);
        }
        routes_val = mapping_obj.get("routes");
    }
    if (!routes_val && manifest_obj.get("routes")) {
        routes_val = manifest_obj.get("routes");
    }
    if (prof.transport == "midi_mcu") {
        // MCU profiles rely on canonical Logic Control / MCU wire mapping + declarative mcu/soft_keys overrides!
        return prof;
    }
    if (!routes_val || !routes_val->is_array() || routes_val->as_array()->empty()) {
        if (err_out) *err_out = "mapping must contain a non-empty 'routes' array";
        return std::nullopt;
    }

    for (const auto& rv : *routes_val->as_array()) {
        if (!rv.is_object()) continue;
        ProfileRoute rt;
        rt.osc_pattern = rv.get_string("osc");
        rt.action_name = rv.get_string("action");
        if (rt.osc_pattern.empty() || rt.osc_pattern[0] != '/' || rt.action_name.empty()) {
            if (err_out) *err_out = "each route requires 'osc' starting with '/' and non-empty 'action'";
            return std::nullopt;
        }
        rt.dir = to_lower_copy(rv.get_string("dir", "both"));
        rt.target = to_lower_copy(rv.get_string("target", "auto"));
        if (rv.get("scale_min") || rv.get("scale_max")) {
            rt.has_custom_scale = true;
            rt.scale_min = rv.get_double("scale_min", 0.0);
            rt.scale_max = rv.get_double("scale_max", 1.0);
        }
        rt.invert = rv.get_bool("invert", false);
        rt.arg_index = static_cast<int>(rv.get_int("arg_index", 0));
        rt.bool_threshold = rv.get_double("bool_threshold", 0.5);
        rt.command = rv.get_string("command", "");
        prof.routes.push_back(std::move(rt));
    }

    if (prof.routes.empty()) {
        if (err_out) *err_out = "no valid routes parsed";
        return std::nullopt;
    }
    return prof;
}

size_t ProfileRegistry::reload_from_disk() {
    std::map<std::string, DeviceProfile> loaded;
    std::error_code ec;
    if (!profiles_dir_.empty() && std::filesystem::exists(profiles_dir_, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(profiles_dir_, ec)) {
            if (!entry.is_directory()) continue;
            auto m_path = entry.path() / "manifest.json";
            auto r_path = entry.path() / "mapping.json";
            auto m_txt = read_text_file(m_path);
            if (!m_txt.has_value()) continue;
            auto mp = parse_json(*m_txt);
            if (!mp.ok) continue;

            JsonValue mapping_val;
            if (auto r_txt = read_text_file(r_path); r_txt.has_value()) {
                auto rp = parse_json(*r_txt);
                if (!rp.ok) continue;
                mapping_val = std::move(rp.value);
            }
            auto prof = parse_profile_objects(mp.value, mapping_val, nullptr);
            if (prof.has_value()) {
                if (prof->id == "default_osc") prof->builtin = true;
                loaded[prof->id] = std::move(*prof);
            }
        }
    }

    std::lock_guard<std::mutex> lk(mu_);
    profiles_ = std::move(loaded);
    ensure_builtin_default_locked();
    return profiles_.size();
}

ProfileImportResult ProfileRegistry::import_profile_json(const std::string& json_text, bool persist_to_disk) {
    ProfileImportResult res;
    auto parsed = parse_json(json_text);
    if (!parsed.ok || !parsed.value.is_object()) {
        res.error = parsed.ok ? "root must be a JSON object" : ("JSON parse error: " + parsed.error);
        return res;
    }

    const JsonValue* manifest_ptr = parsed.value.get("manifest");
    const JsonValue* mapping_ptr = parsed.value.get("mapping");
    JsonValue synthetic_manifest;
    JsonValue synthetic_mapping;

    if (!manifest_ptr) {
        // Unified single-file profile format: {"api_version":1,"id":"...","name":"...","routes":[...]}
        manifest_ptr = &parsed.value;
        mapping_ptr = &parsed.value;
    } else if (!mapping_ptr) {
        mapping_ptr = manifest_ptr;
    }

    std::string err;
    auto prof = parse_profile_objects(*manifest_ptr, *mapping_ptr, &err);
    if (!prof.has_value()) {
        res.error = err;
        return res;
    }

    if (persist_to_disk && !profiles_dir_.empty()) {
        std::error_code ec;
        auto target_dir = profiles_dir_ / prof->id;
        std::filesystem::create_directories(target_dir, ec);
        if (ec) {
            res.error = "failed to create profile directory: " + ec.message();
            return res;
        }
        // Build clean manifest.json and mapping.json
        JsonValue::Object m_obj;
        m_obj["api_version"] = JsonValue{static_cast<double>(prof->api_version)};
        m_obj["id"] = JsonValue{prof->id};
        m_obj["name"] = JsonValue{prof->name};
        m_obj["version"] = JsonValue{prof->version};
        m_obj["author"] = JsonValue{prof->author};
        m_obj["description"] = JsonValue{prof->description};
        m_obj["transport"] = JsonValue{prof->transport};
        m_obj["fallback_default_osc"] = JsonValue{prof->fallback_default_osc};
        if (const auto* s = manifest_ptr->get("settings")) {
            m_obj["settings"] = *s;
        }
        JsonValue::Object r_obj;
        r_obj["api_version"] = JsonValue{static_cast<double>(prof->api_version)};
        r_obj["profile_id"] = JsonValue{prof->id};
        if (const auto* r = mapping_ptr->get("routes")) {
            r_obj["routes"] = *r;
        }
        if (const auto* mcu = mapping_ptr->get("mcu")) {
            r_obj["mcu"] = *mcu;
        }
        if (const auto* sk = mapping_ptr->get("soft_keys")) {
            r_obj["soft_keys"] = *sk;
        }
        {
            std::ofstream mfs(target_dir / "manifest.json", std::ios::binary | std::ios::trunc);
            mfs << dump_json(JsonValue{std::move(m_obj)}) << "\n";
        }
        {
            std::ofstream rfs(target_dir / "mapping.json", std::ios::binary | std::ios::trunc);
            rfs << dump_json(JsonValue{std::move(r_obj)}) << "\n";
        }
    }

    res.profile_id = prof->id;
    res.route_count = prof->routes.size();
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (prof->id == "default_osc") prof->builtin = true;
        profiles_[prof->id] = std::move(*prof);
    }
    res.ok = true;
    return res;
}

bool ProfileRegistry::delete_profile(const std::string& profile_id, std::string* err_out) {
    if (!is_valid_profile_id(profile_id)) {
        if (err_out) *err_out = "invalid profile_id";
        return false;
    }
    if (profile_id == "default_osc") {
        if (err_out) *err_out = "cannot delete built-in default_osc profile";
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = profiles_.find(profile_id);
        if (it == profiles_.end()) {
            if (err_out) *err_out = "profile not found";
            return false;
        }
        profiles_.erase(it);
    }
    if (!profiles_dir_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(profiles_dir_ / profile_id, ec);
    }
    return true;
}

std::vector<DeviceProfile> ProfileRegistry::list_profiles() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<DeviceProfile> out;
    out.reserve(profiles_.size());
    for (const auto& [_, p] : profiles_) out.push_back(p);
    return out;
}

std::optional<DeviceProfile> ProfileRegistry::get_profile(const std::string& profile_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = profiles_.find(profile_id);
    if (it == profiles_.end()) return std::nullopt;
    return it->second;
}

bool ProfileRegistry::has_profile(const std::string& profile_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    return profiles_.count(profile_id) > 0;
}

std::optional<bridge::BridgeAction> ProfileRegistry::translate_inbound(
    const std::string& profile_id,
    const adapters::OscMessage& msg,
    const std::string& device_id,
    uint64_t gesture_id) const {
    if (profile_id.empty() || profile_id == "default_osc") {
        return adapters::osc_to_bridge_action(msg, device_id, gesture_id);
    }

    std::optional<DeviceProfile> prof;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = profiles_.find(profile_id);
        if (it != profiles_.end()) prof = it->second;
    }
    if (!prof.has_value()) {
        return adapters::osc_to_bridge_action(msg, device_id, gesture_id);
    }

    for (const auto& rt : prof->routes) {
        if (!allows_tx(rt)) continue;
        auto m = match_osc_pattern(rt.osc_pattern, msg.address);
        if (!m.matched) continue;

        bridge::BridgeAction act;
        act.device_id = device_id;
        act.gesture_id = gesture_id;
        act.source = bridge::ActionSource::DeviceInput;

        if (rt.target == "selected") {
            act.target_mode = bridge::TargetMode::SelectedTrack;
        } else if (rt.target == "global") {
            act.target_mode = bridge::TargetMode::GlobalTransport;
        } else if (rt.target == "system") {
            act.target_mode = bridge::TargetMode::BridgeSystem;
        } else if (m.bank_slot_0based.has_value()) {
            act.target_mode = bridge::TargetMode::BankSlot;
            act.bank_slot_index = *m.bank_slot_0based;
        } else {
            act.target_mode = bridge::TargetMode::SelectedTrack;
        }
        if (m.sub_slot_0based.has_value()) act.sub_slot_index = *m.sub_slot_0based;

        const size_t ai = static_cast<size_t>(std::max(0, rt.arg_index));
        const bool has_arg = ai < msg.args.size();
        const float fval = has_arg ? osc_arg_float(msg.args[ai], 0.0f) : 1.0f;
        const int32_t ival = has_arg ? osc_arg_int(msg.args[ai], 0) : 1;
        const bool bval = fval >= static_cast<float>(rt.bool_threshold);
        const std::string an = to_lower_copy(rt.action_name);

        if (an == "requestsync") {
            act.target_mode = bridge::TargetMode::BridgeSystem;
            act.op_kind = bridge::ActionOpKind::Momentary;
            act.param = bridge::ControlParam::RequestSync;
            return act;
        }
        if (an == "bankprev") {
            if (has_arg && !bval) return std::nullopt;
            act.target_mode = bridge::TargetMode::BridgeSystem;
            act.op_kind = bridge::ActionOpKind::Momentary;
            act.param = bridge::ControlParam::BankPrev;
            return act;
        }
        if (an == "banknext") {
            if (has_arg && !bval) return std::nullopt;
            act.target_mode = bridge::TargetMode::BridgeSystem;
            act.op_kind = bridge::ActionOpKind::Momentary;
            act.param = bridge::ControlParam::BankNext;
            return act;
        }
        if (an == "nudgeprev") {
            if (has_arg && !bval) return std::nullopt;
            act.target_mode = bridge::TargetMode::BridgeSystem;
            act.op_kind = bridge::ActionOpKind::Momentary;
            act.param = bridge::ControlParam::NudgePrev;
            return act;
        }
        if (an == "nudgenext") {
            if (has_arg && !bval) return std::nullopt;
            act.target_mode = bridge::TargetMode::BridgeSystem;
            act.op_kind = bridge::ActionOpKind::Momentary;
            act.param = bridge::ControlParam::NudgeNext;
            return act;
        }
        if (an == "bankoffset") {
            act.target_mode = bridge::TargetMode::BridgeSystem;
            act.op_kind = bridge::ActionOpKind::SetValue;
            act.param = bridge::ControlParam::BankOffset;
            act.int_val = ival;
            return act;
        }
        if (an == "banklinkpt") {
            act.target_mode = bridge::TargetMode::BridgeSystem;
            act.op_kind = bridge::ActionOpKind::SetValue;
            act.param = bridge::ControlParam::BankLinkPt;
            act.bool_val = bval;
            return act;
        }
        if (an == "transportplay" || an == "transportstop" || an == "transportrecord" || an == "transportloop") {
            if (has_arg && !bval) return std::nullopt;
            act.target_mode = bridge::TargetMode::GlobalTransport;
            act.op_kind = bridge::ActionOpKind::Momentary;
            act.bool_val = true;
            if (an == "transportplay") act.param = bridge::ControlParam::TransportPlay;
            else if (an == "transportstop") act.param = bridge::ControlParam::TransportStop;
            else if (an == "transportrecord") act.param = bridge::ControlParam::TransportRecord;
            else act.param = bridge::ControlParam::TransportLoop;
            return act;
        }
        if (an == "globalcommand") {
            if (!rt.command.empty() && has_arg && !bval) return std::nullopt;
            act.target_mode = bridge::TargetMode::BridgeSystem;
            act.op_kind = bridge::ActionOpKind::Momentary;
            act.param = bridge::ControlParam::GlobalCommand;
            act.text_val = !rt.command.empty() ? rt.command : (has_arg ? osc_arg_str(msg.args[ai]) : "");
            if (act.text_val.empty()) return std::nullopt;
            return act;
        }
        if (an == "fader") {
            act.op_kind = bridge::ActionOpKind::SetValue;
            act.param = bridge::ControlParam::Fader;
            act.axes.push_back({"v", scale_inbound(fval, rt, 0.0f, 1.0f), true});
            return act;
        }
        if (an == "fadertouch") {
            act.op_kind = bridge::ActionOpKind::Momentary;
            act.param = bridge::ControlParam::FaderTouch;
            act.bool_val = bval;
            act.capacitive_touch = true;
            return act;
        }
        if (an == "pan") {
            act.op_kind = bridge::ActionOpKind::SetValue;
            act.param = bridge::ControlParam::Pan;
            act.axes.push_back({"v", scale_inbound(fval, rt, -1.0f, 1.0f), true});
            return act;
        }
        if (an == "pan3d") {
            act.op_kind = bridge::ActionOpKind::SetValue;
            act.param = bridge::ControlParam::Pan3D;
            float x = msg.args.size() > 0 ? scale_inbound(osc_arg_float(msg.args[0]), rt, -1.0f, 1.0f) : 0.0f;
            float y = msg.args.size() > 1 ? scale_inbound(osc_arg_float(msg.args[1]), rt, -1.0f, 1.0f) : 0.0f;
            float z = msg.args.size() > 2 ? scale_inbound(osc_arg_float(msg.args[2]), rt, 0.0f, 1.0f) : 0.0f;
            act.axes.push_back({"x", x, true});
            act.axes.push_back({"y", y, true});
            act.axes.push_back({"z", z, msg.args.size() > 2});
            return act;
        }
        if (an == "mute" || an == "solo" || an == "select" || an == "recordarm") {
            act.op_kind = bridge::ActionOpKind::Toggle;
            act.bool_val = bval;
            if (an == "mute") act.param = bridge::ControlParam::Mute;
            else if (an == "solo") act.param = bridge::ControlParam::Solo;
            else if (an == "select") act.param = bridge::ControlParam::Select;
            else act.param = bridge::ControlParam::RecordArm;
            return act;
        }
        if (an == "automationmode") {
            act.op_kind = bridge::ActionOpKind::SetValue;
            act.param = bridge::ControlParam::AutomationMode;
            if (has_arg && std::holds_alternative<std::string>(msg.args[ai])) {
                act.text_val = std::get<std::string>(msg.args[ai]);
            } else {
                act.int_val = ival;
            }
            return act;
        }
        if (an == "pluginbypass") {
            if (has_arg && !bval) return std::nullopt;
            act.op_kind = bridge::ActionOpKind::Toggle;
            act.param = bridge::ControlParam::PluginBypass;
            return act;
        }
        if (an == "pluginwindow") {
            act.op_kind = bridge::ActionOpKind::SetValue;
            act.param = bridge::ControlParam::PluginWindow;
            act.bool_val = bval;
            return act;
        }
        if (an == "pluginparamdelta") {
            act.op_kind = bridge::ActionOpKind::RelativeDelta;
            act.param = bridge::ControlParam::PluginParamDelta;
            if (msg.args.size() >= 2) {
                act.text_val = osc_arg_str(msg.args[0]);
                act.int_val = osc_arg_int(msg.args[1], 1);
            } else {
                act.text_val = "0";
                act.int_val = ival;
            }
            return act;
        }
        if (an == "sendleveldelta") {
            act.op_kind = bridge::ActionOpKind::RelativeDelta;
            act.param = bridge::ControlParam::SendLevelDelta;
            act.int_val = ival;
            return act;
        }
    }

    if (prof->fallback_default_osc) {
        return adapters::osc_to_bridge_action(msg, device_id, gesture_id);
    }
    return std::nullopt;
}

std::vector<adapters::OscMessage> ProfileRegistry::translate_outbound(
    const std::string& profile_id,
    const bridge::BridgeAction& action) const {
    if (profile_id.empty() || profile_id == "default_osc") {
        return adapters::bridge_action_to_osc(action);
    }

    std::optional<DeviceProfile> prof;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = profiles_.find(profile_id);
        if (it != profiles_.end()) prof = it->second;
    }
    if (!prof.has_value()) {
        return adapters::bridge_action_to_osc(action);
    }

    std::vector<adapters::OscMessage> out;
    auto emit_matching = [&](const std::string& want_action,
                             std::optional<uint32_t> slot,
                             std::optional<uint32_t> sub_slot,
                             const std::function<void(const ProfileRoute&, adapters::OscMessage&)>& fill_args) {
        for (const auto& rt : prof->routes) {
            if (!allows_rx(rt)) continue;
            if (to_lower_copy(rt.action_name) != want_action) continue;
            adapters::OscMessage m;
            m.address = expand_osc_pattern(rt.osc_pattern, slot, sub_slot);
            fill_args(rt, m);
            out.push_back(std::move(m));
        }
    };

    if (action.target_mode == bridge::TargetMode::BridgeSystem) {
        if (action.param == bridge::ControlParam::HostState) {
            emit_matching("hoststate", std::nullopt, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                m.args.push_back(action.text_val);
            });
        } else if (action.param == bridge::ControlParam::BankOffset) {
            emit_matching("bankoffset", std::nullopt, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                m.args.push_back(action.int_val);
            });
        } else if (action.param == bridge::ControlParam::BankLinkPt) {
            emit_matching("banklinkpt", std::nullopt, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                m.args.push_back(static_cast<int32_t>(action.bool_val ? 1 : 0));
            });
        }
        return out;
    }

    if (action.target_mode == bridge::TargetMode::GlobalTransport) {
        std::string an;
        if (action.param == bridge::ControlParam::TransportPlay) an = "transportplay";
        else if (action.param == bridge::ControlParam::TransportStop) an = "transportstop";
        else if (action.param == bridge::ControlParam::TransportRecord) an = "transportrecord";
        else if (action.param == bridge::ControlParam::TransportLoop) an = "transportloop";
        if (!an.empty()) {
            emit_matching(an, std::nullopt, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                m.args.push_back(static_cast<int32_t>(action.bool_val ? 1 : 0));
            });
        }
        return out;
    }

    if (action.target_mode == bridge::TargetMode::BankSlot) {
        uint32_t slot = action.bank_slot_index;
        if (action.param == bridge::ControlParam::Fader) {
            float v = action.axes.empty() ? 0.0f : action.axes[0].value;
            emit_matching("fader", slot, std::nullopt, [&](const ProfileRoute& rt, adapters::OscMessage& m) {
                m.args.push_back(scale_outbound(v, rt, 0.0f, 1.0f));
            });
            if (!action.text_val.empty()) {
                emit_matching("fadertext", slot, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                    m.args.push_back(action.text_val);
                });
            }
        } else if (action.param == bridge::ControlParam::Pan) {
            float v = action.axes.empty() ? 0.0f : action.axes[0].value;
            emit_matching("pan", slot, std::nullopt, [&](const ProfileRoute& rt, adapters::OscMessage& m) {
                m.args.push_back(scale_outbound(v, rt, -1.0f, 1.0f));
            });
            if (!action.text_val.empty()) {
                emit_matching("stripname", slot, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                    m.args.push_back(action.text_val);
                });
            }
        } else if (action.param == bridge::ControlParam::Mute) {
            emit_matching("mute", slot, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                m.args.push_back(static_cast<int32_t>(action.bool_val ? 1 : 0));
            });
            if (!action.text_val.empty()) {
                emit_matching("stripcolor", slot, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                    m.args.push_back(action.text_val);
                });
            }
        } else if (action.param == bridge::ControlParam::Solo) {
            emit_matching("solo", slot, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                m.args.push_back(static_cast<int32_t>(action.bool_val ? 1 : 0));
            });
        } else if (action.param == bridge::ControlParam::Select) {
            emit_matching("select", slot, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                m.args.push_back(static_cast<int32_t>(action.bool_val ? 1 : 0));
            });
        } else if (action.param == bridge::ControlParam::RecordArm) {
            emit_matching("recordarm", slot, std::nullopt, [&](const ProfileRoute&, adapters::OscMessage& m) {
                m.args.push_back(static_cast<int32_t>(action.bool_val ? 1 : 0));
            });
        } else if (action.param == bridge::ControlParam::MeterMain || action.param == bridge::ControlParam::MeterGR) {
            std::string an = (action.param == bridge::ControlParam::MeterGR) ? "metergr" : "metermain";
            float mv = (action.meter_avail == core::MeterAvailability::Unavailable || action.axes.empty())
                           ? -1.0f
                           : action.axes[0].value;
            emit_matching(an, slot, std::nullopt, [&](const ProfileRoute& rt, adapters::OscMessage& m) {
                m.args.push_back(mv < 0.0f ? -1.0f : scale_outbound(mv, rt, 0.0f, 1.0f));
            });
        }
    }
    return out;
}

}  // namespace opendof::profiles
