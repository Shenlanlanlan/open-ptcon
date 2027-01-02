#pragma once

#include "adapters/midi_mcu_adapter.hpp"
#include "adapters/osc_codec.hpp"
#include "bridge/surface_bridge.hpp"
#include "core/engine.hpp"
#include "profiles/profile_registry.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace opendof::adapters {

// Minimal zero-dependency HTTP Control Plane API + RFC 6455 WebSocket server.
// Designed to be headless-first so lightweight native menu-bar / system-tray apps (SwiftUI / AppKit / Win32)
// can control the daemon cleanly over `/api/v1/*` + `/ws?role=control`, while keeping optional static HTML test pages.
class WebWsAdapter {
public:
    WebWsAdapter(bridge::SurfaceBridge& bridge,
                 core::ICoreEngine& engine,
                 uint16_t http_port,
                 std::filesystem::path web_dir,
                 profiles::ProfileRegistry* profiles = nullptr,
                 MidiMcuAdapter* midi_mcu = nullptr);
    ~WebWsAdapter();

    bool start();
    void stop();
    uint16_t bound_port() const { return bound_port_; }
    void broadcast_ws_event(const OscMessage& msg);
    void broadcast_control_event(const OscMessage& msg);

private:
    struct WsClientSession {
        std::atomic<int> fd{-1};
        std::mutex send_mu;
        bool is_control_only{false};

        void close_socket();
    };

    struct HttpResponse {
        std::string status{"200 OK"};
        std::string content_type{"application/json; charset=utf-8"};
        std::string body;
    };

    void accept_loop();
    void handle_client(int fd);
    void handle_websocket_session(int fd, const std::string& req, const std::string& target_url);
    HttpResponse route_http_request(const std::string& method,
                                    const std::string& path_part,
                                    const std::map<std::string, std::string>& qparams,
                                    const std::string& req_body);
    HttpResponse handle_track_api(const std::string& rest,
                                  const std::map<std::string, std::string>& qparams);
    HttpResponse handle_midi_api(const std::string& method,
                                 const std::string& sub,
                                 const std::map<std::string, std::string>& qparams,
                                 const std::string& req_body);
    bool send_ws_text(const std::shared_ptr<WsClientSession>& sess, const std::string& text);
    void reap_finished_threads_locked();

    bridge::SurfaceBridge& bridge_;
    core::ICoreEngine& engine_;
    profiles::ProfileRegistry* profiles_{nullptr};
    MidiMcuAdapter* midi_mcu_{nullptr};
    uint16_t http_port_;
    uint16_t bound_port_{0};
    std::filesystem::path web_dir_;
    int listen_fd_{-1};
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
    std::atomic<uint64_t> next_client_id_{1};

    std::mutex clients_mu_;
    std::set<std::shared_ptr<WsClientSession>> ws_clients_;
    std::set<std::shared_ptr<WsClientSession>> ws_control_clients_;
    std::set<int> active_http_fds_;

    struct WorkerSlot {
        std::thread th;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex workers_mu_;
    std::vector<WorkerSlot> workers_;
};

}  // namespace opendof::adapters
