#pragma once

#include "adapters/osc_codec.hpp"
#include "bridge/surface_bridge.hpp"
#include "profiles/profile_registry.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <thread>

namespace opendof::adapters {

// Non-blocking UDP OSC adapter (works directly with phone OSC apps like TouchOSC / Open Stage Control & ESP32 Wi-Fi).
class OscUdpAdapter {
public:
    OscUdpAdapter(bridge::SurfaceBridge& bridge,
                  uint16_t listen_port,
                  uint16_t default_reply_port = 0,
                  profiles::ProfileRegistry* profiles = nullptr,
                  std::string default_profile_id = "default_osc");
    ~OscUdpAdapter();

    bool start();
    void stop();
    uint16_t bound_port() const { return bound_port_; }

private:
    void recv_loop();
    void send_to_peer(const sockaddr_in& peer, const OscMessage& msg);

    bridge::SurfaceBridge& bridge_;
    uint16_t listen_port_;
    uint16_t default_reply_port_;
    profiles::ProfileRegistry* profiles_{nullptr};
    std::string default_profile_id_{"default_osc"};
    uint16_t bound_port_{0};
    int sock_fd_{-1};
    std::atomic<bool> running_{false};
    std::thread rx_thread_;
    std::mutex peers_mu_;
    std::map<std::string, sockaddr_in> peers_;
};

}  // namespace opendof::adapters
