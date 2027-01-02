#include "adapters/osc_udp_adapter.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace opendof::adapters {

OscUdpAdapter::OscUdpAdapter(bridge::SurfaceBridge& bridge,
                             uint16_t listen_port,
                             uint16_t default_reply_port,
                             profiles::ProfileRegistry* profiles,
                             std::string default_profile_id)
    : bridge_(bridge),
      listen_port_(listen_port),
      default_reply_port_(default_reply_port),
      profiles_(profiles),
      default_profile_id_(std::move(default_profile_id)) {}

OscUdpAdapter::~OscUdpAdapter() {
    stop();
}

bool OscUdpAdapter::start() {
    if (running_.exchange(true)) return true;
    sock_fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock_fd_ < 0) {
        running_.store(false);
        return false;
    }
    int one = 1;
    setsockopt(sock_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    timeval tv{0, 100000};
    setsockopt(sock_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(listen_port_);
    if (::bind(sock_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(sock_fd_);
        sock_fd_ = -1;
        running_.store(false);
        return false;
    }
    socklen_t alen = sizeof(addr);
    if (::getsockname(sock_fd_, reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
        bound_port_ = ntohs(addr.sin_port);
    }
    rx_thread_ = std::thread(&OscUdpAdapter::recv_loop, this);
    return true;
}

void OscUdpAdapter::stop() {
    if (!running_.exchange(false)) return;
    if (rx_thread_.joinable()) rx_thread_.join();
    if (sock_fd_ >= 0) {
        ::close(sock_fd_);
        sock_fd_ = -1;
    }
}

void OscUdpAdapter::send_to_peer(const sockaddr_in& peer, const OscMessage& msg) {
    if (sock_fd_ < 0) return;
    auto bytes = encode_osc(msg);
    ::sendto(sock_fd_, bytes.data(), bytes.size(), 0,
             reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
}

void OscUdpAdapter::recv_loop() {
    uint8_t buf[4096];
    while (running_.load()) {
        pollfd pfd{sock_fd_, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        ssize_t n = ::recvfrom(sock_fd_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&peer), &plen);
        if (n <= 0) continue;

        auto msg = decode_osc(buf, static_cast<size_t>(n));
        if (!msg.has_value()) continue;

        char ip_buf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf));
        uint16_t reply_port = default_reply_port_ ? default_reply_port_ : ntohs(peer.sin_port);
        sockaddr_in reply_addr = peer;
        reply_addr.sin_port = htons(reply_port);
        std::string dev_id = std::string("osc:") + ip_buf + ":" + std::to_string(reply_port);

        bool is_new = false;
        {
            std::lock_guard<std::mutex> lk(peers_mu_);
            if (peers_.count(dev_id) == 0) {
                peers_[dev_id] = reply_addr;
                is_new = true;
            }
        }
        if (is_new) {
            bridge::DeviceViewConfig cfg;
            cfg.device_id = dev_id;
            cfg.transport = "osc_udp";
            cfg.profile_id = default_profile_id_;
            cfg.bank_size = 8;
            if (profiles_) {
                if (auto prof = profiles_->get_profile(cfg.profile_id); prof.has_value()) {
                    cfg.bank_size = prof->default_bank_size;
                    cfg.meter_min_interval_ms = prof->default_meter_fps > 0 ? (1000 / prof->default_meter_fps) : 0;
                }
            }
            bridge_.register_device(cfg, [this, reply_addr, dev_id](const bridge::BridgeAction& act) {
                std::vector<OscMessage> msgs = profiles_
                    ? profiles_->translate_outbound(bridge_.get_device_profile(dev_id), act)
                    : bridge_action_to_osc(act);
                for (const auto& om : msgs) {
                    send_to_peer(reply_addr, om);
                }
            });
        }

        auto act = profiles_
            ? profiles_->translate_inbound(bridge_.get_device_profile(dev_id), *msg, dev_id)
            : osc_to_bridge_action(*msg, dev_id);
        if (act.has_value()) {
            bridge_.handle_device_action(*act);
        }
    }
}

}  // namespace opendof::adapters
