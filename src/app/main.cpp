#include "adapters/midi_mcu_adapter.hpp"
#include "adapters/osc_udp_adapter.hpp"
#include "adapters/web_ws_adapter.hpp"
#include "bridge/surface_bridge.hpp"
#include "core/engine.hpp"
#include "platform/platform.hpp"
#include "profiles/profile_registry.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop.store(true); }
}  // namespace

int main(int argc, char** argv) {
    bool dry_run = false;
    bool headless = false;
    int virtual_mcu_count = 0;
    std::string coex_mode_str = "auto";
    uint16_t osc_port = 9000;
    uint16_t http_port = 8080;
    std::filesystem::path web_dir = "web-test";
    std::filesystem::path profiles_dir = "profiles";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--dry-run") dry_run = true;
        else if (arg == "--headless") headless = true;
        else if (arg == "--midi-virtual") virtual_mcu_count = 1;
        else if (arg == "--midi-virtual-count" && i + 1 < argc) virtual_mcu_count = std::max(0, std::min(4, std::stoi(argv[++i])));
        else if (arg == "--osc-port" && i + 1 < argc) osc_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--http-port" && i + 1 < argc) http_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--web-dir" && i + 1 < argc) web_dir = argv[++i];
        else if (arg == "--profiles-dir" && i + 1 < argc) profiles_dir = argv[++i];
        else if (arg == "--coexistence" && i + 1 < argc) coex_mode_str = argv[++i];
    }
    if (headless) web_dir.clear();

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);  // Prevent WebSocket/TCP peer disconnect from killing daemon & orphaning dns-sd!

    auto plat = opendof::platform::create_default_platform();
    std::string lan_ip = plat->local_lan_ipv4();
    opendof::core::EuDOFEngine engine(std::move(plat), dry_run);
    engine.set_coexistence_mode(opendof::core::parse_coexistence_mode(coex_mode_str));

    opendof::profiles::ProfileRegistry profiles(profiles_dir);
    opendof::bridge::SurfaceBridge bridge(engine);
    opendof::adapters::OscUdpAdapter osc(bridge, osc_port, 0, &profiles);
    opendof::adapters::MidiMcuAdapter mcu(bridge, profiles);
    opendof::adapters::WebWsAdapter web(bridge, engine, http_port, web_dir, &profiles, &mcu);
    mcu.set_ports_changed_callback([&web](size_t count) {
        web.broadcast_ws_event({"/bridge/midi_changed", {static_cast<int32_t>(count)}});
    });
    bridge.set_devices_changed_callback([&web](size_t count) {
        web.broadcast_ws_event({"/bridge/devices_changed", {static_cast<int32_t>(count)}});
    });
    bridge.set_global_event_callback([&web](const opendof::bridge::BridgeAction& act) {
        for (const auto& om : opendof::adapters::bridge_action_to_osc(act)) {
            web.broadcast_control_event(om);
        }
    });

    // Bring up local Control Plane API, OSC, and MIDI ports IMMEDIATELY (<10ms) so native Menu Bar apps
    // can connect and show live connection progress while Pro Tools cold-reads large sessions asynchronously!
    if (!osc.start()) {
        std::cerr << "[opendof-bridge] Failed to bind OSC UDP port " << osc_port << "\n";
        return 1;
    }
    mcu.start(true);
    for (int vi = 0; vi < virtual_mcu_count; ++vi) {
        std::string vname = "open-ptcon MCU " + std::to_string(vi + 1);
        mcu.attach_port(vname, "ssl_uf8_mcu", vi, vi > 0, true);
    }
    if (!web.start()) {
        std::cerr << "[opendof-bridge] Failed to bind Web HTTP/WS port " << http_port << "\n";
        return 1;
    }
    auto coex = engine.coexistence_status();
    std::cout << "[opendof-bridge] Running (" << (dry_run ? "DRY-RUN" : "LIVE")
              << (headless ? ", HEADLESS" : "") << ")\n"
              << "  Control Plane API     : http://127.0.0.1:" << web.bound_port() << "/api/v1/info\n";
    if (!headless) {
        std::cout << "  Web Virtual OSC Mixer : http://127.0.0.1:" << web.bound_port() << "\n"
                  << "  Surround/Atmos Panner : http://127.0.0.1:" << web.bound_port() << "/panner\n"
                  << "  Devices & Profiles UI : http://127.0.0.1:" << web.bound_port() << "/devices\n";
    }
    std::cout << "  OSC UDP Listen Port   : " << lan_ip << ":" << osc.bound_port() << "\n"
              << "  MIDI MCU Attached     : " << mcu.attached_ports().size()
              << " port(s) (OS MIDI ports visible: " << mcu.list_os_ports().size() << ")\n"
              << "  Loaded Device Profiles: " << profiles.list_profiles().size() << " (from " << profiles_dir.string() << ")\n"
              << "  Coexistence Mode      : " << opendof::core::coexistence_mode_name(coex.mode)
              << " (EuControl=" << (coex.eucontrol_running ? "ON" : "OFF")
              << ", 0x71_suppressed=" << (coex.bank_link_write_suppressed ? "YES" : "NO") << ")\n"
              << "  Host State            : " << opendof::core::host_state_name(engine.host_state()) << std::endl;

    engine.start(/*async_connect=*/!dry_run);

    while (!g_stop.load()) {
        bridge.wait_and_flush_egress(16);
        engine.tick_timeouts(150);
    }

    web.stop();
    mcu.stop();
    osc.stop();
    engine.stop();
    std::cout << "[opendof-bridge] Clean shutdown.\n";
    return 0;
}
