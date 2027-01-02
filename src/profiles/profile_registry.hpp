#pragma once

#include "adapters/osc_codec.hpp"
#include "bridge/actions.hpp"
#include "profiles/mini_json.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace opendof::profiles {

struct ProfileSettingDef {
    std::string key;
    std::string label;
    std::string type;
    double default_num{0.0};
    std::string default_str;
    double min_val{0.0};
    double max_val{0.0};
};

struct ProfileRoute {
    std::string osc_pattern;
    std::string action_name;
    std::string dir{"both"};       // "tx" (device->bridge), "rx" (bridge->device), "both"
    std::string target{"auto"};    // "auto", "bank_slot", "selected", "global", "system"
    double scale_min{0.0};
    double scale_max{1.0};
    bool has_custom_scale{false};
    bool invert{false};
    int arg_index{0};
    double bool_threshold{0.5};
    std::string command;           // optional fixed Pro Tools command path for GlobalCommand
};

struct McuProfileConfig {
    std::string port_match;
    uint8_t sysex_device_id{0x14};
    uint8_t extender_sysex_device_id{0x15};
    std::string color_sysex_mode{"none"};  // "none" | "mcu_72_8color"
    bool has_master_fader{false};
    bool meter_enable_sysex{true};
    bool vertical_meters{true};
    std::string default_follow_mode{"linked"};
    std::string default_bank_group{"mcu"};
    std::map<uint8_t, std::string> soft_key_commands;  // MCU note -> Pro Tools GlobalCommand path
};

struct DeviceProfile {
    int api_version{1};
    std::string id;
    std::string name;
    std::string version{"1.0.0"};
    std::string author;
    std::string description;
    std::string transport{"osc_udp"};  // "osc_udp" | "midi_mcu"
    uint32_t default_bank_size{8};
    int64_t default_meter_fps{30};
    bool fallback_default_osc{true};
    bool builtin{false};
    std::vector<ProfileSettingDef> settings;
    std::vector<ProfileRoute> routes;
    McuProfileConfig mcu;
};

struct ProfileImportResult {
    bool ok{false};
    std::string profile_id;
    std::string error;
    size_t route_count{0};
};

// Tier-1 Declarative Device Profile Registry:
// - Loads profiles/<id>/{manifest.json, mapping.json} from disk (zero C++ recompilation for new controllers).
// - Supports hot plugin-style import via single-file or manifest+mapping JSON bundle with strict validation.
// - Translates OSC <-> internal BridgeAction bidirectionally per device's bound profile_id.
class ProfileRegistry {
public:
    explicit ProfileRegistry(std::filesystem::path profiles_dir = "profiles");

    // Scan profiles_dir and load all valid profiles (always keeps built-in default_osc available).
    size_t reload_from_disk();

    // Validate & install a JSON profile bundle (either {"manifest":{...},"mapping":{...}} or unified single-file JSON).
    ProfileImportResult import_profile_json(const std::string& json_text, bool persist_to_disk = true);

    bool delete_profile(const std::string& profile_id, std::string* err_out = nullptr);

    std::vector<DeviceProfile> list_profiles() const;
    std::optional<DeviceProfile> get_profile(const std::string& profile_id) const;
    bool has_profile(const std::string& profile_id) const;

    // Bidirectional OSC <-> BridgeAction translation using the device's bound profile_id.
    std::optional<bridge::BridgeAction> translate_inbound(
        const std::string& profile_id,
        const adapters::OscMessage& msg,
        const std::string& device_id,
        uint64_t gesture_id = 0) const;

    std::vector<adapters::OscMessage> translate_outbound(
        const std::string& profile_id,
        const bridge::BridgeAction& action) const;

    const std::filesystem::path& profiles_dir() const { return profiles_dir_; }

    static bool is_valid_profile_id(const std::string& id);

private:
    static std::optional<DeviceProfile> parse_profile_objects(
        const JsonValue& manifest_obj,
        const JsonValue& mapping_obj,
        std::string* err_out);

    void ensure_builtin_default_locked();

    std::filesystem::path profiles_dir_;
    mutable std::mutex mu_;
    std::map<std::string, DeviceProfile> profiles_;
};

}  // namespace opendof::profiles
