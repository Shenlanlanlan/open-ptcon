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
    uint16_t osc_port = 9000;
    uint16_t http_port = 8080;
    std::filesystem::path web_dir = "web-test";
    std::filesystem::path profiles_dir = "profiles";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--dry-run") dry_run = true;
        else if (arg == "--osc-port" && i + 1 < argc) osc_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--http-port" && i + 1 < argc) http_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--web-dir" && i + 1 < argc) web_dir = argv[++i];
        else if (arg == "--profiles-dir" && i + 1 < argc) profiles_dir = argv[++i];
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);  // Prevent WebSocket/TCP peer disconnect from killing daemon & orphaning dns-sd!

    auto plat = opendof::platform::create_default_platform();
    std::string lan_ip = plat->local_lan_ipv4();
    opendof::core::EuDOFEngine engine(std::move(plat), dry_run);
    engine.start();

    opendof::profiles::ProfileRegistry profiles(profiles_dir);
    opendof::bridge::SurfaceBridge bridge(engine);
    opendof::adapters::OscUdpAdapter osc(bridge, osc_port, 0, &profiles);
    opendof::adapters::WebWsAdapter web(bridge, engine, http_port, web_dir, &profiles);

    if (!osc.start()) {
        std::cerr << "[opendof-bridge] Failed to bind OSC UDP port " << osc_port << "\n";
        return 1;
    }
    if (!web.start()) {
        std::cerr << "[opendof-bridge] Failed to bind Web HTTP/WS port " << http_port << "\n";
        return 1;
    }

    std::cout << "[opendof-bridge] Running (" << (dry_run ? "DRY-RUN" : "LIVE") << ")\n"
              << "  Web Virtual OSC Mixer : http://127.0.0.1:" << web.bound_port() << "\n"
              << "  Surround/Atmos Panner : http://127.0.0.1:" << web.bound_port() << "/panner\n"
              << "  Devices & Profiles UI : http://127.0.0.1:" << web.bound_port() << "/devices\n"
              << "  OSC UDP Listen Port   : " << lan_ip << ":" << osc.bound_port() << "\n"
              << "  Loaded Device Profiles: " << profiles.list_profiles().size() << " (from " << profiles_dir.string() << ")\n"
              << "  Host State            : " << opendof::core::host_state_name(engine.host_state()) << "\n";

    while (!g_stop.load()) {
        bridge.wait_and_flush_egress(16);
        engine.tick_timeouts(150);
    }

    web.stop();
    osc.stop();
    engine.stop();
    std::cout << "[opendof-bridge] Clean shutdown.\n";
    return 0;
}
