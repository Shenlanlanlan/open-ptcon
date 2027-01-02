#pragma once

#include "adapters/mcu_codec.hpp"
#include "bridge/surface_bridge.hpp"
#include "platform/midi_port.hpp"
#include "profiles/profile_registry.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace opendof::adapters {

// Zero-dependency Mackie Control Universal (MCU) MIDI adapter (SSL UF8 Priority #1, X-Touch, QCon, FaderPort, Logic Control).
// Translates OS MIDI (CoreMIDI / WinMM / Mock) <-> SurfaceBridge BridgeActions using declarative midi_mcu Profiles.
class MidiMcuAdapter {
public:
    MidiMcuAdapter(bridge::SurfaceBridge& bridge,
                   profiles::ProfileRegistry& profiles,
                   std::unique_ptr<platform::IMidiBackend> midi_backend = nullptr);
    ~MidiMcuAdapter();

    bool start(bool auto_discover = true);
    void stop();

    // Manually attach an OS MIDI port pair or create a macOS virtual MIDI endpoint (great for hardware-free testing!).
    bool attach_port(const std::string& port_name,
                     const std::string& profile_id = "generic_mcu",
                     int32_t group_order = 0,
                     bool is_extender = false,
                     bool create_virtual = false);
    void detach_port(const std::string& port_name);

    // Scan OS MIDI ports and auto-attach matching MCU hardware (e.g. SSL V-MIDI Port 1..4, X-Touch).
    size_t auto_discover_and_attach();

    std::vector<platform::MidiPortInfo> list_os_ports() const;
    std::vector<std::string> attached_ports() const;

private:
    enum class VPotMode { Pan, Send, Plugin };

    struct McuUnitState {
        std::string port_name;
        std::string device_id;
        std::string profile_id;
        uint8_t sysex_dev_id{mcu::SYSEX_DEV_MCU};
        bool color_sysex_72{false};
        bool has_master_fader{false};
        std::map<uint8_t, std::string> soft_key_commands;

        mcu::MidiStreamParser parser;
        VPotMode vpot_mode{VPotMode::Pan};
        bool flip{false};
        uint16_t touch_mask{0};
        std::array<uint64_t, 8> strip_gesture_ids{};
        std::array<float, 8> pan_norm{};
        std::array<bool, 8> mute_state{};
        std::array<bool, 8> solo_state{};
        std::array<bool, 8> select_state{};
        std::array<bool, 8> rec_state{};

        // 2x56 LCD shadow buffers + 8-color shadow buffer (diff-send only changed rows!)
        std::array<std::string, 8> lcd_row0{};
        std::array<std::string, 8> lcd_row1{};
        std::string last_sent_row0;
        std::string last_sent_row1;
        std::array<uint8_t, 8> strip_colors{7, 7, 7, 7, 7, 7, 7, 7};
        bool colors_dirty{false};
    };

    void on_midi_rx(const std::string& port_name, const uint8_t* data, size_t len);
    void handle_parsed_msg(McuUnitState& unit, const mcu::MidiPacketMsg& msg);
    void on_bridge_action(const std::string& port_name, const bridge::BridgeAction& act);
    void force_release_all_touches(McuUnitState& unit);
    void send_assign_leds(McuUnitState& unit);
    void flush_lcd_if_changed(McuUnitState& unit, uint8_t row);

    bridge::SurfaceBridge& bridge_;
    profiles::ProfileRegistry& profiles_;
    std::unique_ptr<platform::IMidiBackend> midi_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> next_gesture_id_{1};
    mutable std::mutex mu_;
    std::map<std::string, std::unique_ptr<McuUnitState>> units_;
};

}  // namespace opendof::adapters
