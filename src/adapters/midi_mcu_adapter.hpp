#pragma once

#include "adapters/mcu_codec.hpp"
#include "bridge/surface_bridge.hpp"
#include "platform/midi_port.hpp"
#include "profiles/profile_registry.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace opendof::adapters {

struct McuAttachedPortInfo {
    std::string port_name;
    std::string device_id;
    std::string profile_id;
    int32_t group_order{0};
    bool is_extender{false};
    bool is_virtual{false};
    uint8_t sysex_dev_id{mcu::SYSEX_DEV_MCU};
};

// Zero-dependency Mackie Control Universal (MCU) MIDI adapter (SSL UF8 Priority #1, X-Touch, QCon, FaderPort, Logic Control).
// Translates OS MIDI (CoreMIDI / WinMM / Mock) <-> SurfaceBridge BridgeActions using declarative midi_mcu Profiles.
class MidiMcuAdapter {
public:
    using PortsChangedCb = std::function<void(size_t attached_count)>;

    MidiMcuAdapter(bridge::SurfaceBridge& bridge,
                   profiles::ProfileRegistry& profiles,
                   std::unique_ptr<platform::IMidiBackend> midi_backend = nullptr);
    ~MidiMcuAdapter();

    void set_ports_changed_callback(PortsChangedCb cb);

    bool start(bool auto_discover = true);
    void stop();
    // Wait until all queued inbound MIDI actions have been dispatched to SurfaceBridge (useful for deterministic tests).
    void flush_inbound_queue();

    // Manually attach an OS MIDI port pair or create a macOS virtual MIDI endpoint (great for hardware-free testing!).
    bool attach_port(const std::string& port_name,
                     const std::string& profile_id = "generic_mcu",
                     int32_t group_order = 0,
                     bool is_extender = false,
                     bool create_virtual = false);
    bool detach_port(const std::string& port_name);
    bool resync_port(const std::string& port_name);

    // Detach disappeared real OS ports & auto-attach newly plugged matching MCU hardware (e.g. SSL V-MIDI Port 1..4, X-Touch).
    size_t auto_discover_and_attach();
    size_t reconcile_os_ports();

    std::vector<platform::MidiPortInfo> list_os_ports() const;
    std::vector<std::string> attached_ports() const;
    std::vector<McuAttachedPortInfo> list_attached_units() const;

private:
    enum class VPotMode { Pan, Send, Plugin };

    struct McuUnitState {
        std::string port_name;
        std::string device_id;
        std::string profile_id;
        int32_t group_order{0};
        bool is_extender{false};
        bool is_virtual{false};
        uint8_t sysex_dev_id{mcu::SYSEX_DEV_MCU};
        bool color_sysex_72{false};
        bool has_master_fader{false};
        bool enable_meters{true};
        bool vertical_meters{true};
        std::map<uint8_t, std::string> soft_key_commands;

        mcu::MidiStreamParser parser;
        VPotMode vpot_mode{VPotMode::Pan};
        bool flip{false};
        uint16_t touch_mask{0};
        std::array<uint64_t, 8> strip_gesture_ids{};
        std::array<float, 8> fader_norm{};
        std::array<float, 8> pan_norm{};
        std::array<bool, 8> strip_available{};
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
    void enqueue_inbound_actions(std::vector<bridge::BridgeAction>& actions);
    void inbound_worker_loop();
    void handle_parsed_msg_locked(McuUnitState& unit,
                                  const mcu::MidiPacketMsg& msg,
                                  std::vector<bridge::BridgeAction>& out_actions);
    void on_bridge_action(const std::string& port_name, const bridge::BridgeAction& act);
    void collect_release_all_touches_locked(McuUnitState& unit, std::vector<bridge::BridgeAction>& out_actions);
    void send_meter_init(const McuUnitState& unit);
    void send_assign_leds(const McuUnitState& unit);
    void flush_lcd_if_changed(McuUnitState& unit, uint8_t row);
    void notify_ports_changed(size_t count);

    bridge::SurfaceBridge& bridge_;
    profiles::ProfileRegistry& profiles_;
    std::unique_ptr<platform::IMidiBackend> midi_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> next_gesture_id_{1};
    mutable std::mutex mu_;
    PortsChangedCb ports_changed_cb_;
    std::map<std::string, std::unique_ptr<McuUnitState>> units_;

    // Dedicated non-realtime worker thread so CoreMIDI read_proc NEVER blocks on TCP/EUCON RPCs!
    std::mutex inbound_mu_;
    std::condition_variable inbound_cv_;
    std::condition_variable inbound_idle_cv_;
    std::deque<bridge::BridgeAction> inbound_queue_;
    bool inbound_busy_{false};
    std::thread inbound_thread_;
};

}  // namespace opendof::adapters
