#pragma once

#include "adapters/osc_codec.hpp"
#include "bridge/surface_bridge.hpp"
#include "core/engine.hpp"
#include "profiles/profile_registry.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>

namespace opendof::adapters {

// Minimal zero-dependency HTTP + RFC 6455 WebSocket server for the bare-bones Web virtual OSC mixer & diagnostics.
class WebWsAdapter {
public:
    WebWsAdapter(bridge::SurfaceBridge& bridge,
                 core::ICoreEngine& engine,
                 uint16_t http_port,
                 std::filesystem::path web_dir,
                 profiles::ProfileRegistry* profiles = nullptr);
    ~WebWsAdapter();

    bool start();
    void stop();
    uint16_t bound_port() const { return bound_port_; }
    void broadcast_ws_event(const OscMessage& msg);
    void broadcast_control_event(const OscMessage& msg);

private:
    void accept_loop();
    void handle_client(int fd);
    bool send_ws_text(int fd, const std::string& text);

    bridge::SurfaceBridge& bridge_;
    core::ICoreEngine& engine_;
    profiles::ProfileRegistry* profiles_{nullptr};
    uint16_t http_port_;
    uint16_t bound_port_{0};
    std::filesystem::path web_dir_;
    int listen_fd_{-1};
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
    std::atomic<uint64_t> next_client_id_{1};
    std::mutex ws_send_mu_;
    std::mutex ws_clients_mu_;
    std::set<int> ws_clients_;
    std::set<int> ws_control_clients_;
};

}  // namespace opendof::adapters
