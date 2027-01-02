#include "core/engine.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <netinet/in.h>
#include <poll.h>
#include <random>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

namespace opendof::core {

namespace {

std::string make_random_hex_id() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dis;
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(16) << dis(gen) << std::setw(16) << dis(gen);
    return oss.str();
}

std::string make_random_uuid_upper() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<uint32_t> dis(0, 0xFFFFFFFFu);
    uint32_t a = dis(gen), b = dis(gen), c = dis(gen), d = dis(gen);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%08X-%04X-%04X-%04X-%04X%08X",
                  a, (b >> 16) & 0xFFFF, (b & 0x0FFF) | 0x4000,
                  ((c >> 16) & 0x3FFF) | 0x8000, c & 0xFFFF, d);
    return buf;
}

uint32_t make_random_node_id() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<uint32_t> dis(0x100, 0xFFFF);
    return 0x77AA0000u | dis(gen);
}

bool send_all_fd(int fd, const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::send(fd, data + off, len - off, 0);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

}  // namespace

EuDOFEngine::EuDOFEngine(std::unique_ptr<platform::IPlatform> platform, bool dry_run)
    : platform_(std::move(platform)),
      dry_run_(dry_run),
      client_id_(make_random_hex_id()),
      our_node_id_(make_random_node_id()),
      topology_(allocator_, metrics_, client_id_),
      meter_engine_(allocator_, metrics_),
      send_queue_(
          [this](const OperationToken& tok) { return topology_.validate_token(tok); },
          [this](const std::vector<uint8_t>& frame, std::string& err) { return wire_send_tcp(frame, err); }) {
    transport_state_["play"] = false;
    transport_state_["stop"] = true;
    transport_state_["record"] = false;
    transport_state_["loop"] = false;
}

EuDOFEngine::~EuDOFEngine() {
    stop();
}

void EuDOFEngine::set_host_state(HostState s) {
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        host_state_ = s;
    }
    HostFeedbackEvent ev;
    ev.kind = HostFeedbackEvent::Kind::HostStateChanged;
    ev.host_state = s;
    ev.event_mono_ms = platform_->monotonic_ms();
    emit_feedback(ev);
}

bool EuDOFEngine::start() {
    if (running_.exchange(true)) return true;
    send_queue_.start();

    if (dry_run_) {
        topology_.begin_new_connection_epoch(1, 1);
        meter_engine_.bind_fixed_udp_port(1, 59901);
        init_dry_run_tracks();
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            session_name_ = "DryRun_16Track_Studio_Demo";
        }
        set_host_state(HostState::Ready);
        return true;
    }

    // Live mode onboarding check: NEVER dlopen/link libEuCon2.dylib, only check disk existence!
    if (!platform_->is_eucon_runtime_installed()) {
        set_host_state(HostState::MissingEuconLib);
        return false;
    }

    bool ok = connect_and_attach_live();
    supervisor_thread_ = std::thread(&EuDOFEngine::supervisor_loop, this);
    return ok;
}

void EuDOFEngine::teardown_live_connection() {
    conn_active_.store(false);
    cb_alive_.store(false);
    cb_ready_cv_.notify_all();
    if (mdns_reg_) {
        mdns_reg_->stop();
        mdns_reg_.reset();
    }
    if (cb_conn_fd_ >= 0) { ::shutdown(cb_conn_fd_, SHUT_RDWR); ::close(cb_conn_fd_); cb_conn_fd_ = -1; }
    if (cb_listen_fd_ >= 0) { ::shutdown(cb_listen_fd_, SHUT_RDWR); ::close(cb_listen_fd_); cb_listen_fd_ = -1; }
    if (udp_fd_ >= 0) { ::close(udp_fd_); udp_fd_ = -1; }
    {
        std::lock_guard<std::mutex> lk(tcp_send_mu_);
        if (tcp_fd_ >= 0) { ::shutdown(tcp_fd_, SHUT_RDWR); ::close(tcp_fd_); tcp_fd_ = -1; }
    }
    if (cb_thread_.joinable()) cb_thread_.join();
    if (keepalive_thread_.joinable()) keepalive_thread_.join();
    if (udp_thread_.joinable()) udp_thread_.join();
    {
        std::lock_guard<std::mutex> lk(live_meter_mu_);
        active_live_meters_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        transport_cmds_.clear();
        cmd_roots_.clear();
        all_cmds_.clear();
        all_cmds_loaded_ = false;
        pan_axes_cache_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(tsil_mu_);
        tsil_cache_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(raw_cb_mu_);
        recent_cb_events_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(tables_mu_);
        auto_table_guid_.clear();
        auto_table_.clear();
        all_tables_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(pan_watch_mu_);
        cached_pan_params_.clear();
        watched_pan_by_tsil_.clear();
        pan_subblock_slot_base_ = 0;
        active_pan_blk_hid_ = 0;
        active_pan_blk_gen_ = 0;
    }
}

void EuDOFEngine::stop() {
    if (!running_.exchange(false)) return;
    conn_active_.store(false);
    send_queue_.stop();
    // Stop mDNS & shutdown sockets FIRST so supervisor/callback threads wake up immediately (<5ms)
    // and dns-sd is NEVER orphaned even if an RPC was in flight!
    if (mdns_reg_) {
        mdns_reg_->stop();
        mdns_reg_.reset();
    }
    if (cb_conn_fd_ >= 0) { ::shutdown(cb_conn_fd_, SHUT_RDWR); }
    {
        std::lock_guard<std::mutex> lk(tcp_send_mu_);
        if (tcp_fd_ >= 0) { ::shutdown(tcp_fd_, SHUT_RDWR); }
    }
    if (supervisor_thread_.joinable()) supervisor_thread_.join();
    teardown_live_connection();
}

void EuDOFEngine::supervisor_loop() {
    int64_t next_reconnect_ms = 0;
    while (running_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        if (!running_.load()) break;

        int64_t now_ms = platform_->monotonic_ms();
        bool need_reconnect = rpc_tainted_.load() || !cb_alive_.load() ||
                              topology_.reconnect_escalation_pending() ||
                              (host_state() == HostState::WaitingProTools);

        if (need_reconnect) {
            if (now_ms < next_reconnect_ms) continue;
            if (!platform_->is_eucon_runtime_installed()) {
                set_host_state(HostState::MissingEuconLib);
                next_reconnect_ms = now_ms + 2000;
                continue;
            }
            set_host_state(HostState::SessionLoadingOrReconnecting);
            topology_.handle_host_disconnected();
            teardown_live_connection();
            if (connect_and_attach_live()) {
                refresh_requested_.store(false);
                next_reconnect_ms = 0;
            } else {
                next_reconnect_ms = platform_->monotonic_ms() + 1500;
            }
            continue;
        }

        // Coalesce burst 0x0015 topology callbacks (e.g. R6 observed 2x 0x0015 per add-track) for 150 ms
        if (refresh_requested_.load()) {
            int64_t since = now_ms - last_0015_mono_ms_.load();
            if (since >= 150) {
                refresh_requested_.store(false);
                refresh_tracks_live();
            }
            continue;
        }

        // Poll Pro Tools DAW Click Focus (0x7F), Leftmost Bank (0x71), and Attention Track (0x4D) every ~200ms!
        static int64_t next_focus_poll_ms = 0;
        if (host_state() == HostState::Ready && now_ms >= next_focus_poll_ms) {
            next_focus_poll_ms = now_ms + 200;
            auto match_track_by_pid = [&](const std::string& raw_pid) -> std::optional<TrackSnapshot> {
                if (raw_pid.empty()) return std::nullopt;
                std::string low_pid = raw_pid;
                std::transform(low_pid.begin(), low_pid.end(), low_pid.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                for (const auto& t : topology_.tracks_snapshot()) {
                    if (t.key.guid.empty()) continue;
                    std::string low_g = t.key.guid;
                    std::transform(low_g.begin(), low_g.end(), low_g.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (low_pid.find(low_g) != std::string::npos) return t;
                }
                return std::nullopt;
            };

            // 1) 0x7F: DAW Click Focus
            auto rf = rpc_call(wire::build_get_node_str_attr_0001(wire::ATTR_NODE_DAW_CLICK_FOCUS),
                               wire::IFACE_ATTR, 0x0001, 1200);
            if (rf.has_value()) {
                std::string raw_pid = wire::parse_utf16be_len_prefixed_reply(rf->payload);
                if (!raw_pid.empty() && raw_pid != last_daw_focus_pid_) {
                    last_daw_focus_pid_ = raw_pid;
                    if (auto t = match_track_by_pid(raw_pid); t.has_value()) {
                        {
                            std::lock_guard<std::mutex> lk(state_mu_);
                            last_daw_focus_idx_ = static_cast<int32_t>(t->index);
                            last_daw_focus_name_ = t->name;
                        }
                        HostFeedbackEvent ev;
                        ev.kind = HostFeedbackEvent::Kind::DawFocusChanged;
                        ev.track = t->key;
                        ev.track_index = t->index;
                        ev.display_text = t->name;
                        ev.event_mono_ms = now_ms;
                        emit_feedback(ev);
                    }
                }
            }

            // 2) 0x71: DAW Leftmost Bank Track (reflects Mix Window / Avid S1 bank & nudge position!)
            auto rl = rpc_call(wire::build_get_node_str_attr_0001(wire::ATTR_NODE_LEFTMOST_BANK),
                               wire::IFACE_ATTR, 0x0001, 1200);
            if (rl.has_value()) {
                std::string raw_pid = wire::parse_utf16be_len_prefixed_reply(rl->payload);
                if (!raw_pid.empty() && raw_pid != last_daw_leftmost_pid_) {
                    last_daw_leftmost_pid_ = raw_pid;
                    if (auto t = match_track_by_pid(raw_pid); t.has_value()) {
                        {
                            std::lock_guard<std::mutex> lk(state_mu_);
                            last_daw_leftmost_idx_ = static_cast<int32_t>(t->index);
                            last_daw_leftmost_name_ = t->name;
                        }
                        HostFeedbackEvent ev;
                        ev.kind = HostFeedbackEvent::Kind::DawLeftmostBankChanged;
                        ev.track = t->key;
                        ev.track_index = t->index;
                        ev.display_text = t->name;
                        ev.event_mono_ms = now_ms;
                        emit_feedback(ev);
                    }
                }
            }

            // 3) 0x4D: Attention Track (diagnostic & S1 attention tracking)
            auto ra = rpc_call(wire::build_get_node_str_attr_0001(wire::ATTR_NODE_ATTENTION_TRACK),
                               wire::IFACE_ATTR, 0x0001, 1200);
            if (ra.has_value()) {
                std::string raw_pid = wire::parse_utf16be_len_prefixed_reply(ra->payload);
                if (!raw_pid.empty() && raw_pid != last_daw_attention_pid_) {
                    last_daw_attention_pid_ = raw_pid;
                    if (auto t = match_track_by_pid(raw_pid); t.has_value()) {
                        std::lock_guard<std::mutex> lk(state_mu_);
                        last_daw_attention_idx_ = static_cast<int32_t>(t->index);
                        last_daw_attention_name_ = t->name;
                    }
                }
            }
        }
    }
}

void EuDOFEngine::resolve_transport_commands_live(const std::vector<std::pair<uint32_t, uint32_t>>& cmd_roots) {
    // Walk ONLY the "Transport" command root (fast <10ms) to cache Play / Stop / Record / Loop handles!
    std::map<std::string, ControlHandle> found;
    std::function<void(uint32_t, uint32_t, const std::string&, int)> walk;
    walk = [&](uint32_t hid, uint32_t gen, const std::string& prefix, int depth) {
        if (depth > 4) return;
        auto r67 = rpc_call(wire::build_get_children_0067(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0067);
        if (r67.has_value()) {
            auto children = wire::parse_0067_children(r67->payload);
            if (!children.empty()) {
                for (const auto& ch : children) {
                    std::string full = prefix + "/" + ch.name;
                    if (ch.node_type == 0x0E) {
                        walk(ch.handle_id, ch.handle_gen, full, depth + 1);
                    } else {
                        if (full == "Transport/Playback/Play") found["play"] = {ch.handle_id, ch.handle_gen, ch.node_type, 0};
                        else if (full == "Transport/Playback/Stop") found["stop"] = {ch.handle_id, ch.handle_gen, ch.node_type, 0};
                        else if (full == "Transport/Record/Record") found["record"] = {ch.handle_id, ch.handle_gen, ch.node_type, 0};
                        else if (full == "Transport/Record/Loop Record") found["loop_record"] = {ch.handle_id, ch.handle_gen, ch.node_type, 0};
                    }
                }
                return;
            }
        }
        auto r2a = rpc_call(wire::build_get_leaves_002a(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x002A);
        if (r2a.has_value()) {
            for (const auto& lf : wire::parse_002a_leaves(r2a->payload)) {
                std::string full = prefix + "/" + lf.name;
                if (full == "Transport/Playback/Play") found["play"] = {lf.handle_id, lf.handle_gen, lf.node_type, 0};
                else if (full == "Transport/Playback/Stop") found["stop"] = {lf.handle_id, lf.handle_gen, lf.node_type, 0};
                else if (full == "Transport/Record/Record") found["record"] = {lf.handle_id, lf.handle_gen, lf.node_type, 0};
                else if (full == "Transport/Record/Loop Record") found["loop_record"] = {lf.handle_id, lf.handle_gen, lf.node_type, 0};
            }
        }
    };

    for (const auto& [hid, gen] : cmd_roots) {
        auto r21 = rpc_call(wire::build_get_prop_bag_0021(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0021);
        if (!r21.has_value()) continue;
        auto bag = wire::parse_prop_bag_0021(r21->payload);
        if (bag.prop_03_guid_or_name == "Transport") {
            walk(hid, gen, "Transport", 0);
            break;
        }
    }
    std::fprintf(stderr, "[eudof-core] resolved transport_cmds=%zu (from %zu cmd_roots)\n",
                 found.size(), cmd_roots.size());
    std::lock_guard<std::mutex> lk(cmd_mu_);
    transport_cmds_ = std::move(found);
}

bool EuDOFEngine::connect_and_attach_live() {
    conn_active_.store(true);
    auto port_opt = platform_->find_protools_eudof_port();
    if (!port_opt.has_value()) {
        set_host_state(HostState::WaitingProTools);
        return false;
    }
    pt_port_ = *port_opt;

    // 1. Connect TCP to Pro Tools local EuDOF port (127.0.0.1:<pt_port_>)
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        set_host_state(HostState::WaitingProTools);
        return false;
    }
    sockaddr_in pt_addr{};
    pt_addr.sin_family = AF_INET;
    pt_addr.sin_port = htons(pt_port_);
    inet_pton(AF_INET, "127.0.0.1", &pt_addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&pt_addr), sizeof(pt_addr)) != 0) {
        ::close(fd);
        set_host_state(HostState::WaitingProTools);
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(tcp_send_mu_);
        tcp_fd_ = fd;
        rpc_tainted_.store(false);
        rpc_framer_.clear();
        rpc_rx_queue_.clear();
    }

    auto cur_id = topology_.identity();
    uint64_t new_epoch = cur_id.conn_epoch + 1;
    if (new_epoch > 1) our_node_id_ = make_random_node_id();
    topology_.begin_new_connection_epoch(new_epoch, cur_id.session_instance_id + 1);
    meter_engine_.reset_for_new_epoch(new_epoch);

    // 2. Handshake RPC 0x0001 -> learn pt_node_id_
    auto r1 = rpc_call(wire::build_connect_0001(), wire::IFACE_NODE, 0x0001);
    if (!r1.has_value() || r1->payload.size() < 4) {
        set_host_state(HostState::WaitingProTools);
        return false;
    }
    pt_node_id_ = wire::read_u32_be(r1->payload.data());

    // 3. Start reverse callback TCP listener + advertise via OS mDNS (dns-sd) + send 0x000B AttachSurface
    auto mdns = platform_->detect_mdns_host_info();
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return false;
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in laddr{};
    laddr.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr);
    laddr.sin_port = htons(0);
    if (::bind(lfd, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr)) != 0 || ::listen(lfd, 4) != 0) {
        ::close(lfd);
        return false;
    }
    socklen_t llen = sizeof(laddr);
    ::getsockname(lfd, reinterpret_cast<sockaddr*>(&laddr), &llen);
    uint16_t cb_port = ntohs(laddr.sin_port);
    cb_listen_fd_ = lfd;

    {
        std::lock_guard<std::mutex> lk(cb_ready_mu_);
        cb_connected_ = false;
    }
    cb_thread_ = std::thread(&EuDOFEngine::callback_server_loop, this, lfd, new_epoch);

    // Use 2,000,000+ range so our mDNS node_num NEVER collides with Avid Pro Tools / EuControl (pid * 10 < 1,000,000)!
    uint32_t node_num = 2000000u + (our_node_id_ & 0x7FFFFu);
    std::string svc_name = "EUCON_Node_Browser " + mdns.host_mac_id + " " + std::to_string(node_num);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        our_mdns_service_ = svc_name;
    }
    if (!running_.load()) return false;
    mdns_reg_ = platform_->register_mdns_service(svc_name, mdns.service_type, cb_port, mdns.host_mac_id, node_num);
    for (int i = 0; i < 11 && running_.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!running_.load()) return false;

    std::string surf_guid = make_random_uuid_upper();
    auto r_att = rpc_call(wire::build_attach_000b(svc_name, surf_guid, our_node_id_, "Artist"),
                          wire::IFACE_NODE, 0x000B, 6000);
    if (!r_att.has_value()) {
        set_host_state(HostState::WaitingProTools);
        return false;
    }
    if (r_att->payload.size() >= 8) {
        pt_node_id_ = wire::read_u32_be(r_att->payload.data() + r_att->payload.size() - 8);
    }

    // Wait for Pro Tools to establish the reverse callback TCP channel
    {
        std::unique_lock<std::mutex> lk(cb_ready_mu_);
        if (!cb_ready_cv_.wait_for(lk, std::chrono::seconds(4), [&]() { return cb_connected_; })) {
            set_host_state(HostState::WaitingProTools);
            return false;
        }
    }

    // 4. Start monotonic 4.0s keepalive (0x0018)
    keepalive_thread_ = std::thread(&EuDOFEngine::keepalive_loop, this, new_epoch);

    // 5. Negotiate Meter API V2 (attrs 0x5E=4 & 0x5F=4) + bind ONE fixed local UDP endpoint per conn_epoch!
    std::string err;
    wire_send_tcp(wire::build_node_int_attr_0013(wire::ATTR_NODE_METER_API_SURFACE, 4), err);
    wire_send_tcp(wire::build_node_int_attr_0013(wire::ATTR_NODE_METER_API_PROC, 4), err);

    int ufd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd >= 0) {
        setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in uaddr{};
        uaddr.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &uaddr.sin_addr);
        uaddr.sin_port = htons(0);
        if (::bind(ufd, reinterpret_cast<sockaddr*>(&uaddr), sizeof(uaddr)) == 0) {
            socklen_t ulen = sizeof(uaddr);
            ::getsockname(ufd, reinterpret_cast<sockaddr*>(&uaddr), &ulen);
            udp_port_ = ntohs(uaddr.sin_port);
            udp_fd_ = ufd;
            meter_engine_.bind_fixed_udp_port(new_epoch, udp_port_);
            wire_send_tcp(wire::build_node_str_attr_0013(wire::ATTR_NODE_METER_ADDR,
                                                         "127.0.0.1:" + std::to_string(udp_port_)), err);
            udp_thread_ = std::thread(&EuDOFEngine::udp_meter_loop, this, ufd, new_epoch);
        } else {
            ::close(ufd);
        }
    }

    // Brief settle so Pro Tools finishes pushing initial 0x0007 value tables
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // 6. Query session metadata & enumerate tracks
    auto r_sess = rpc_call(wire::build_get_session_info_000a(), wire::IFACE_SESSION, 0x000A);
    if (r_sess.has_value()) {
        auto strs = wire::extract_u16be_ascii_strings(r_sess->payload, 2, 10);
        if (!strs.empty()) {
            std::lock_guard<std::mutex> lk(state_mu_);
            session_name_ = strs.front();
        }
    }

    refresh_tracks_live();
    if (topology_.tracks_snapshot().empty()) {
        set_host_state(HostState::NoSession);
    } else {
        set_host_state(HostState::Ready);
    }
    return true;
}

std::optional<wire::DofFrame> EuDOFEngine::rpc_call(const std::vector<uint8_t>& req_frame,
                                                    uint32_t expect_iface, uint16_t expect_meth,
                                                    int timeout_ms) {
    std::lock_guard<std::mutex> rlk(rpc_mu_);
    if (rpc_tainted_.load()) return std::nullopt;
    std::string err;
    if (!wire_send_tcp(req_frame, err)) {
        rpc_tainted_.store(true);
        return std::nullopt;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    uint8_t buf[65536];
    while (rpc_rx_queue_.empty()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            rpc_tainted_.store(true);
            return std::nullopt;
        }
        int rem_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pollfd pfd{tcp_fd_, POLLIN, 0};
        int pr = ::poll(&pfd, 1, std::min(rem_ms, 200));
        if (pr == 0) continue;
        if (pr < 0) {
            rpc_tainted_.store(true);
            return std::nullopt;
        }
        ssize_t n = ::recv(tcp_fd_, buf, sizeof(buf), 0);
        if (n <= 0) {
            rpc_tainted_.store(true);
            return std::nullopt;
        }
        std::string ferr;
        auto frames = rpc_framer_.feed(buf, static_cast<size_t>(n), ferr);
        if (!ferr.empty()) {
            rpc_tainted_.store(true);
            return std::nullopt;
        }
        for (auto& f : frames) rpc_rx_queue_.push_back(std::move(f));
    }

    auto rep = std::move(rpc_rx_queue_.front());
    rpc_rx_queue_.erase(rpc_rx_queue_.begin());
    if (rep.iface != expect_iface || rep.meth != expect_meth) {
        rpc_tainted_.store(true);
        return std::nullopt;
    }
    return rep;
}

void EuDOFEngine::callback_server_loop(int listen_fd, uint64_t epoch) {
    int cfd = -1;
    while (running_.load() && conn_active_.load() && topology_.identity().conn_epoch == epoch) {
        pollfd pfd{listen_fd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLNVAL | POLLERR | POLLHUP)) return;
        cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd >= 0) break;
        if (!conn_active_.load()) return;
    }
    if (cfd < 0) return;

    cb_conn_fd_ = cfd;
    cb_alive_.store(true);
    {
        std::lock_guard<std::mutex> lk(cb_ready_mu_);
        cb_connected_ = true;
    }
    cb_ready_cv_.notify_all();

    wire::DofFramer framer;
    uint8_t buf[65536];
    auto ack_writer = [cfd](const std::vector<uint8_t>& ack) {
        return send_all_fd(cfd, ack.data(), ack.size());
    };

    while (running_.load() && conn_active_.load() && topology_.identity().conn_epoch == epoch) {
        pollfd pfd{cfd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLNVAL | POLLERR)) break;
        ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        std::string ferr;
        auto frames = framer.feed(buf, static_cast<size_t>(n), ferr);
        if (!ferr.empty()) break;
        for (const auto& f : frames) {
            handle_inbound_callback_frame(f, ack_writer);
        }
    }
    if (topology_.identity().conn_epoch == epoch) {
        cb_alive_.store(false);
    }
}

void EuDOFEngine::keepalive_loop(uint64_t epoch) {
    auto next_t = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (running_.load() && conn_active_.load() && topology_.identity().conn_epoch == epoch && !rpc_tainted_.load()) {
        auto now = std::chrono::steady_clock::now();
        if (now < next_t) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        next_t = now + std::chrono::seconds(4);
        std::string err;
        if (!wire_send_tcp(wire::build_keepalive_0018(our_node_id_), err)) {
            rpc_tainted_.store(true);
            break;
        }
        metrics_.increment_counter("keepalive_sent_total");
    }
}

void EuDOFEngine::udp_meter_loop(int udp_fd, uint64_t epoch) {
    uint8_t buf[65535];
    while (running_.load() && conn_active_.load() && topology_.identity().conn_epoch == epoch) {
        pollfd pfd{udp_fd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLNVAL | POLLERR | POLLHUP)) break;
        ssize_t n = ::recvfrom(udp_fd, buf, sizeof(buf), 0, nullptr, nullptr);
        if (n <= 0) continue;
        int64_t now_ms = platform_->monotonic_ms();
        std::optional<uint32_t> exp_nid = pt_node_id_ ? std::optional<uint32_t>(pt_node_id_) : std::nullopt;
        if (!meter_engine_.ingest_eubm_datagram(buf, static_cast<size_t>(n), exp_nid, now_ms)) {
            continue;
        }
        // Broadcast updated live meter values to SurfaceBridge (non-blocking drop-old-keep-latest egress!)
        std::vector<MeterKey> keys;
        {
            std::lock_guard<std::mutex> lk(live_meter_mu_);
            keys = active_live_meters_;
        }
        for (const auto& mk : keys) {
            auto rec = meter_engine_.get_record(mk);
            if (!rec.has_value()) continue;
            HostFeedbackEvent ev;
            ev.kind = HostFeedbackEvent::Kind::MeterChanged;
            ev.track = {mk.track_hid, mk.track_gen, mk.track_guid};
            ev.meter_func = mk.meter_func;
            ev.meter_avail = rec->availability;
            ev.meter_db = rec->latest_db;
            ev.event_mono_ms = now_ms;
            emit_feedback(ev);
        }
    }
}

bool EuDOFEngine::refresh_tracks_live() {
    if (dry_run_) return true;
    auto r02 = rpc_call(wire::build_root_handles_0002(), wire::IFACE_NODE, 0x0002);
    if (!r02.has_value()) return false;
    auto roots = wire::parse_root_handles_0002(r02->payload);

    std::vector<TrackSnapshot> tracks;
    std::vector<std::pair<uint32_t, uint32_t>> cmd_roots;
    uint32_t t_idx = 0;
    for (const auto& [hid, gen] : roots) {
        auto r21 = rpc_call(wire::build_get_prop_bag_0021(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0021);
        if (!r21.has_value()) continue;
        auto bag = wire::parse_prop_bag_0021(r21->payload);
        bool is_track = !bag.prop_2c_track_type.empty() ||
                        (!bag.prop_03_guid_or_name.empty() && bag.prop_03_guid_or_name.front() == '{');
        if (!is_track) {
            cmd_roots.emplace_back(hid, gen);
            continue;
        }

        TrackSnapshot ts;
        ts.index = t_idx++;
        ts.key.handle_id = hid;
        ts.key.handle_gen = gen;
        ts.key.guid = !bag.prop_03_guid_or_name.empty() ? bag.prop_03_guid_or_name : bag.prop_1e_alt_guid;
        ts.track_type = bag.prop_2c_track_type;
        if (bag.prop_2d_color_argb != 0) {
            char cbuf[16];
            std::snprintf(cbuf, sizeof(cbuf), "#%06x", bag.prop_2d_color_argb & 0xFFFFFFu);
            ts.color_hex = cbuf;
        }

        auto r67 = rpc_call(wire::build_get_children_0067(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0067);
        if (r67.has_value()) {
            auto children = wire::parse_0067_children(r67->payload);
            for (const auto& ch : children) {
                ControlHandle h{ch.handle_id, ch.handle_gen, ch.node_type, ch.func_p23};
                ts.roles[ch.role] = h;
                if (ts.p23_map.count(ch.func_p23) == 0) ts.p23_map[ch.func_p23] = h;

                // Read live track name (1), output routing (3), visual track number (4), and channel format (5)
                if (ch.node_type == 15 && (ch.func_p23 == wire::P23_TRACK_NAME || ch.func_p23 == 3u || ch.func_p23 == 4u || ch.func_p23 == 5u)) {
                    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
                    if (sl.has_value()) {
                        ScopedTempSlot guard(allocator_, *sl, 2);
                        topology_.register_known_aux_range(*sl, 2);
                        auto r2f = rpc_call(wire::build_bind_control_002f(
                                                pt_node_id_, ch.handle_id, ch.handle_gen, our_node_id_,
                                                ch.node_type, ch.func_p23, *sl),
                                            wire::IFACE_ENGINE, 0x002F);
                        if (r2f.has_value()) {
                            std::string lbl = wire::decode_first_label_002f(r2f->payload);
                            if (ch.func_p23 == wire::P23_TRACK_NAME) ts.name = lbl;
                            else if (ch.func_p23 == 3u) ts.output_routing = lbl;
                            else if (ch.func_p23 == 4u) ts.track_number = lbl;
                            else if (ch.func_p23 == 5u) ts.channel_format = lbl;
                            std::string uerr;
                            if (!wire_send_tcp(wire::build_unbind_control_0088(
                                                   pt_node_id_, ch.handle_id, ch.handle_gen, our_node_id_, *sl), uerr)) {
                                guard.mark_unsafe();
                            }
                        } else {
                            guard.mark_unsafe();
                        }
                    }
                }
            }
        }
        if (ts.name.empty()) ts.name = "Track " + std::to_string(ts.index + 1);
        tracks.push_back(std::move(ts));
    }

    // Sort tracks by Pro Tools visual Mix/Edit track number (p23=4) instead of raw 0x0002 creation order!
    auto parse_tnum = [](const std::string& s) -> std::pair<bool, int> {
        size_t i = 0;
        while (i < s.size() && (s[i] < '0' || s[i] > '9')) ++i;
        if (i >= s.size()) return {false, 0};
        try { return {true, std::stoi(s.substr(i))}; } catch (...) { return {false, 0}; }
    };
    std::stable_sort(tracks.begin(), tracks.end(), [&](const TrackSnapshot& a, const TrackSnapshot& b) {
        auto pa = parse_tnum(a.track_number);
        auto pb = parse_tnum(b.track_number);
        if (pa.first != pb.first) return pa.first;
        if (pa.first && pa.second != pb.second) return pa.second < pb.second;
        return a.index < b.index;
    });
    for (size_t i = 0; i < tracks.size(); ++i) {
        tracks[i].index = static_cast<uint32_t>(i);
        if (tracks[i].track_number.empty()) tracks[i].track_number = std::to_string(i + 1);
    }

    auto diff = topology_.apply_track_enumeration(tracks);

    // P0-1: Safely close ONLY same-session deleted track slots (NEVER release stale-session handles!)
    for (const auto& dead : diff.slots_to_close_same_session) {
        std::string off_err;
        bool off_ok = wire_send_tcp(wire::build_processor_attr_006f(
                                        pt_node_id_, dead.track.handle_id, dead.track.handle_gen,
                                        our_node_id_, dead.local_proc_id, 0x0B, 0, dead.local_proc_gen),
                                    off_err);
        topology_.confirm_quarantined_slot_closed(dead.fader_local_slot, off_ok);
    }

    if (diff.reconnect_required) {
        // Supervisor loop will cleanly reconnect & rotate our_node_id!
        return true;
    }

    // Cache command roots & Transport command handles once per connection
    {
        bool need_cmds = false;
        {
            std::lock_guard<std::mutex> lk(cmd_mu_);
            if (!cmd_roots.empty()) cmd_roots_ = cmd_roots;
            need_cmds = transport_cmds_.empty();
        }
        if (need_cmds && !cmd_roots.empty()) {
            resolve_transport_commands_live(cmd_roots);
        }
    }

    // Populate initial live fader & switch LED states via cold-read 0x002F + RAII 0x0088 unbind.
    // Wait briefly for Pro Tools to deliver the 1024-entry Volume 0x0007 Value Table BEFORE reading
    // Track #1..#8 — otherwise Track #1..#8 could run while vol_table_guid_ is still empty!
    auto updated = topology_.tracks_snapshot();
    if (!updated.empty()) {
        bool have_vtable = false;
        {
            std::lock_guard<std::mutex> lk(tables_mu_);
            have_vtable = !vol_table_guid_.empty();
        }
        if (!have_vtable) {
            // Trigger one 0x002F bind on Track 0's fader so Pro Tools pushes the 1024-entry 0x0007 table immediately.
            if (auto ctrl0 = resolve_track_control(updated[0].key, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER); ctrl0.has_value()) {
                if (auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp); sl.has_value()) {
                    ScopedTempSlot guard(allocator_, *sl, 2);
                    topology_.register_known_aux_range(*sl, 2);
                    (void)rpc_call(wire::build_bind_control_002f(
                                       pt_node_id_, ctrl0->handle_id, ctrl0->handle_gen,
                                       our_node_id_, 2, wire::P23_VOLUME_FADER, *sl),
                                   wire::IFACE_ENGINE, 0x002F);
                    std::string uerr;
                    if (!wire_send_tcp(wire::build_unbind_control_0088(
                                           pt_node_id_, ctrl0->handle_id, ctrl0->handle_gen, our_node_id_, *sl), uerr)) {
                        guard.mark_unsafe();
                    }
                }
            }
            for (int w = 0; w < 25 && running_.load(); ++w) {
                {
                    std::lock_guard<std::mutex> lk(tables_mu_);
                    if (!vol_table_guid_.empty()) { have_vtable = true; break; }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
    }
    for (auto& t : updated) {
        auto rb = read_fader_live_002f(t.key);
        if (rb.ok) {
            t.fader_norm = static_cast<float>(rb.index) / 1023.0f;
            t.fader_text = rb.label;
        }
        if (auto solo_st = read_strip_led_live_002f(t.key, wire::PT_ROLE_SOLO); solo_st.has_value()) {
            t.solo = *solo_st;
        }
        if (auto sel_st = read_strip_led_live_002f(t.key, wire::PT_ROLE_SELECT); sel_st.has_value()) {
            t.selected = *sel_st;
        }
        if (auto rec_st = read_strip_led_live_002f(t.key, wire::PT_ROLE_RECORD_LED); rec_st.has_value()) {
            t.rec_arm = *rec_st;
        }
    }
    if (!updated.empty()) {
        topology_.apply_track_enumeration(updated);
        set_host_state(HostState::Ready);
    } else {
        set_host_state(HostState::NoSession);
    }

    HostFeedbackEvent ev;
    ev.kind = HostFeedbackEvent::Kind::TracksUpdated;
    ev.event_mono_ms = platform_->monotonic_ms();
    emit_feedback(ev);
    return true;
}

LiveFaderReadback EuDOFEngine::read_fader_live_002f(const TrackKey& track) {
    LiveFaderReadback out;
    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (const auto& t : dry_tracks_) {
            if (t.key == track) {
                out.ok = true;
                out.index = static_cast<uint16_t>(std::lround(t.fader_norm * 1023.0f));
                out.label = t.fader_text;
                return out;
            }
        }
        return out;
    }

    auto ctrl = resolve_track_control(track, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER);
    if (!ctrl.has_value()) return out;

    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) return out;
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);

    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, ctrl->handle_id, ctrl->handle_gen,
                            our_node_id_, 2, wire::P23_VOLUME_FADER, *sl),
                        wire::IFACE_ENGINE, 0x002F);
    std::string uerr;
    if (!wire_send_tcp(wire::build_unbind_control_0088(
                           pt_node_id_, ctrl->handle_id, ctrl->handle_gen, our_node_id_, *sl), uerr)) {
        guard.mark_unsafe();
    }
    if (!r2f.has_value()) return out;

    std::string vguid;
    for (int w = 0; w < 10; ++w) {
        {
            std::lock_guard<std::mutex> lk(tables_mu_);
            vguid = vol_table_guid_;
        }
        if (!vguid.empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (vguid.empty()) return out;

    auto parsed = wire::decode_fader_002f_reply(r2f->payload, vguid);
    if (!parsed.has_value()) return out;

    out.ok = true;
    out.index = parsed->index;
    {
        std::lock_guard<std::mutex> lk(tables_mu_);
        if (parsed->index < vol_table_.size()) {
            out.db = vol_table_[parsed->index].fval;
            out.label = vol_table_[parsed->index].long_label;
        }
    }
    return out;
}

void EuDOFEngine::init_dry_run_tracks() {
    static const char* kNames[16] = {
        "Kick", "Snare", "Bass", "Lead Vocal",
        "BGV L", "BGV R", "Piano", "Synth Pad",
        "FX Verb", "FX Delay", "Dialogue", "Ambience 5.1",
        "Atmos Bed", "Music Stem", "Drum Bus", "Master"
    };
    static const char* kColors[16] = {
        "#e05252", "#e07b52", "#d9a74a", "#52b788",
        "#4895ef", "#4361ee", "#7209b7", "#b5179e",
        "#2a9d8f", "#264653", "#e76f51", "#f4a261",
        "#4cc9f0", "#8ac926", "#ff595e", "#adb5bd"
    };
    std::vector<TrackSnapshot> tracks;
    for (uint32_t i = 0; i < 16; ++i) {
        TrackSnapshot t;
        t.index = i;
        t.key.handle_id = 1000 + i;
        t.key.handle_gen = 1;
        char gbuf[64];
        std::snprintf(gbuf, sizeof(gbuf), "{00000000-0000-4000-8000-%012u}", i + 1);
        t.key.guid = gbuf;
        t.name = kNames[i];
        t.track_number = std::to_string(i + 1);
        t.track_type = (i == 15) ? "Master" : ((i >= 8 && i <= 14) ? "Aux" : "Audio");
        t.channel_format = (i == 12) ? "7.1.2" : ((i == 11) ? "5.1" : ((i <= 3) ? "Mono" : "Stereo"));
        t.output_routing = (i == 12) ? "Atmos 7.1.2" : ((i == 11) ? "Surround 5.1" : ((i == 13) ? "+Object 11-12" : "Main L-R"));
        t.color_hex = kColors[i];
        t.fader_norm = 0.75f;
        t.fader_text = format_fader_db(t.fader_norm);
        t.roles[wire::PT_ROLE_FADER] = {2000 + i, 1, 7, wire::P23_VOLUME_FADER};
        t.p23_map[wire::P23_VOLUME_FADER] = {2000 + i, 1, 7, wire::P23_VOLUME_FADER};
        if (i == 11 || i == 12 || i == 13) {
            t.p23_map[56u] = {3000 + i, 1, 7, 56u};
        }

        // Populate realistic simulated mode-5 surround/Atmos panner parameters for dry-run testing
        std::vector<PluginParamInfo> pps;
        auto add_p = [&](uint32_t idx, const char* nm, uint32_t max_v, uint32_t cur, const char* disp,
                         std::vector<std::string> chs = {}) {
            PluginParamInfo p;
            p.index = idx;
            p.name = nm;
            p.handle_id = 40000u + i * 100u + idx;
            p.handle_gen = 1;
            p.tsil_id = p.handle_id;
            p.max_val = max_v;
            p.raw_int = cur;
            p.display = disp;
            p.choices = std::move(chs);
            p.has_value = true;
            pps.push_back(std::move(p));
        };
        if (i == 13) {
            // Stereo Atmos Object (exact Pro Tools 2026.4 dual-channel parameter schema!)
            add_p(0, "Left Zone Mask", 5, 0, "All", {"All", "F/S", "F/R", "FC/R", "Front", "Rear"});
            add_p(1, "Left Height Mode", 3, 0, "FreeForm", {"FreeForm", "Wedge", "Sphere", "Ceiling"});
            add_p(2, "Left Size", 100, 0, "0");
            add_p(3, "Left Center %", 100, 100, "100");
            add_p(4, "Left LFE", 1023, 0, "--");
            add_p(5, "Left Height", 100, 0, "0");
            add_p(6, "Left Front/Rear", 200, 200, "100");
            add_p(7, "Left Front", 200, 0, "-100");
            add_p(8, "Right Zone Mask", 5, 0, "All", {"All", "F/S", "F/R", "FC/R", "Front", "Rear"});
            add_p(9, "Right Height Mode", 3, 0, "FreeForm", {"FreeForm", "Wedge", "Sphere", "Ceiling"});
            add_p(10, "Right Size", 100, 0, "0");
            add_p(11, "Right Center %", 100, 100, "100");
            add_p(12, "Right LFE", 1023, 0, "--");
            add_p(13, "Right Height", 100, 0, "0");
            add_p(14, "Right Front/Rear", 200, 200, "100");
            add_p(15, "Right Front", 200, 200, "100");
            add_p(17, "Left Front/Rear Divergence", 100, 100, "100");
            add_p(18, "Left Rear Divergence", 100, 100, "100");
            add_p(19, "Left Front Divergence", 100, 100, "100");
            add_p(21, "Right Front/Rear Divergence", 100, 100, "100");
            add_p(22, "Right Rear Divergence", 100, 100, "100");
            add_p(23, "Right Front Divergence", 100, 100, "100");
            add_p(28, "Inverse Pan", 1, 1, "On", {"Off", "On"});
            add_p(29, "Rear Inverse", 1, 1, "On", {"Off", "On"});
            add_p(30, "Front/Rear Inverse", 1, 0, "Off", {"Off", "On"});
            add_p(31, "Link", 1, 1, "On", {"Off", "On"});
            add_p(32, "Left Side %", 100, 100, "100");
            add_p(33, "Left Rear", 200, 0, "-100");
            add_p(34, "Right Side %", 100, 100, "100");
            add_p(35, "Right Rear", 200, 200, "100");
        } else if (i == 11 || i == 12) {
            add_p(0, "Zone Mask", 5, 0, "All", {"All", "F/S", "F/R", "FC/R", "Front", "Rear"});
            add_p(1, "Height Mode", 3, 0, "FreeForm", {"FreeForm", "Wedge", "Sphere", "Ceiling"});
            add_p(2, "Size", 100, 0, "0");
            add_p(3, "Center %", 100, 100, "100");
            add_p(4, "LFE", 1023, 0, "--");
            if (i == 12) add_p(5, "Height", 100, 0, "0");
            add_p(6, "Front/Rear", 200, 200, "100");
            add_p(7, "Front", 200, 100, "0");
            add_p(13, "Front/Rear Divergence", 100, 100, "100");
            add_p(14, "Rear Divergence", 100, 100, "100");
            add_p(15, "Front Divergence", 100, 100, "100");
            if (i == 12) add_p(16, "Side %", 100, 100, "100");
            add_p(17, "Rear", 200, 100, "0");
        } else if (t.channel_format == "Stereo") {
            add_p(0, "Left Pan", 200, 0, "-100");
            add_p(1, "Right Pan", 200, 200, "100");
            add_p(2, "Link", 1, 0, "Off", {"Off", "On"});
            add_p(3, "Inverse Pan", 1, 0, "Off", {"Off", "On"});
        } else {
            add_p(0, "Pan", 200, 100, "0");
        }
        {
            std::lock_guard<std::mutex> plk(pan_watch_mu_);
            dry_pan_params_[t.key] = std::move(pps);
        }
        tracks.push_back(std::move(t));
    }
    topology_.apply_track_enumeration(tracks, std::make_pair(1u, 1u));
    std::lock_guard<std::mutex> lk(state_mu_);
    dry_tracks_ = tracks;
}

void EuDOFEngine::handle_inbound_callback_frame(
    const wire::DofFrame& frame,
    const std::function<bool(const std::vector<uint8_t>&)>& ack_writer) {
    // 1. High-priority synchronous callback ACK bypass (NEVER waits on write queue or global lock!).
    if (auto ack = wire::build_sync_callback_ack(frame); ack.has_value()) {
        if (ack_writer) {
            ack_writer(*ack);
        } else {
            std::string err;
            send_queue_.send_sync_ack_now(*ack, err);
        }
        if (frame.iface == wire::IFACE_ENGINE && frame.meth == 0x0045) {
            metrics_.increment_counter("cb_0045_ack_total");
        }
    }

    // 2. Value Table 0x0007 (caches ALL Pro Tools value tables + dedicated Volume 1024 & Automation 12 caches!)
    if (frame.iface == wire::IFACE_ENGINE && frame.meth == 0x0007) {
        auto vt = wire::parse_value_table_0007(frame.payload);
        if (!vt.guid.empty() && !vt.entries.empty()) {
            std::lock_guard<std::mutex> lk(tables_mu_);
            all_tables_[vt.guid] = vt.entries;
            if (vt.entries.size() == 1024) {
                const auto& last_lbl = vt.entries.back().long_label;
                if (last_lbl == "12.0 dB" || last_lbl == "+12.0 dB") {
                    vol_table_guid_ = vt.guid;
                    vol_table_ = std::move(vt.entries);
                }
            } else if (vt.entries.size() >= 6 && vt.entries.size() <= 24) {
                auto has_lbl = [&](const char* want) {
                    for (const auto& e : vt.entries) {
                        std::string low = e.long_label;
                        std::transform(low.begin(), low.end(), low.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (low == want) return true;
                    }
                    return false;
                };
                if (has_lbl("off") && has_lbl("read") && has_lbl("touch") && has_lbl("latch")) {
                    if (vt.entries.size() == 12 || auto_table_.empty()) {
                        auto_table_guid_ = vt.guid;
                        auto_table_ = std::move(vt.entries);
                    }
                }
            }
        }
        return;
    }

    // 2b. Real-time TSIL (0x0000) knob / plugin / pan / send parameter values & UTF-16LE display strings!
    if (frame.iface == wire::IFACE_ENGINE && frame.meth == 0x0000) {
        auto updates = wire::parse_tsil_0000(frame.payload);
        if (!updates.empty()) {
            std::vector<HostFeedbackEvent> pan_events;
            const int64_t now_ms = platform_->monotonic_ms();
            {
                std::lock_guard<std::mutex> lk(tsil_mu_);
                for (const auto& u : updates) {
                    tsil_cache_[u.param_id] = u;
                }
            }
            tsil_cv_.notify_all();

            // Stream watched panner parameter changes live to WebSocket / SurfaceBridge!
            {
                std::lock_guard<std::mutex> plk(pan_watch_mu_);
                for (const auto& u : updates) {
                    auto wit = watched_pan_by_tsil_.find(u.param_id);
                    if (wit == watched_pan_by_tsil_.end()) continue;
                    const auto& w = wit->second;
                    std::string disp = u.display;
                    uint32_t max_v = w.max_val;
                    uint32_t raw_v = u.raw_int;
                    if (u.kind == wire::TsilUpdate::Kind::Float && max_v > 0) {
                        raw_v = static_cast<uint32_t>(std::lround(std::clamp(u.fval, 0.0f, 1.0f) * static_cast<float>(max_v)));
                    }
                    if (disp.empty() && !w.vt_guid.empty()) {
                        std::lock_guard<std::mutex> tlk(tables_mu_);
                        auto tit = all_tables_.find(w.vt_guid);
                        if (tit != all_tables_.end() && !tit->second.empty()) {
                            max_v = static_cast<uint32_t>(tit->second.size() - 1);
                            if (raw_v < tit->second.size()) {
                                disp = tit->second[raw_v].long_label;
                                if (disp.empty()) disp = tit->second[raw_v].med_label;
                            }
                        }
                    }
                    // Keep cached_pan_params_ fresh
                    auto cit = cached_pan_params_.find(w.track);
                    if (cit != cached_pan_params_.end()) {
                        for (auto& cp : cit->second) {
                            if (cp.tsil_id == u.param_id || cp.handle_id == w.handle_id) {
                                cp.raw_int = raw_v;
                                if (!disp.empty()) cp.display = disp;
                                cp.has_value = true;
                                break;
                            }
                        }
                    }
                    uint32_t live_trk_idx = w.track_index;
                    if (auto ts = topology_.find_track_by_key(w.track); ts.has_value()) {
                        live_trk_idx = ts->index;
                    }
                    HostFeedbackEvent ev;
                    ev.kind = HostFeedbackEvent::Kind::PanParamChanged;
                    ev.track = w.track;
                    ev.track_index = live_trk_idx;
                    ev.switch_name = w.name;
                    ev.raw_int = raw_v;
                    ev.max_val = max_v;
                    ev.display_text = disp;
                    ev.event_mono_ms = now_ms;
                    pan_events.push_back(std::move(ev));
                }
            }
            for (const auto& ev : pan_events) emit_feedback(ev);
        }
        return;
    }

    // 3. Topology change notification (0x0015 / 0x0004): mark dirty, cancel stale queued writes, schedule async refresh!
    if (frame.iface == wire::IFACE_NODE && frame.meth == 0x0015) {
        topology_.mark_topology_dirty();
        send_queue_.cancel_invalid_queued();
        last_0015_mono_ms_.store(platform_->monotonic_ms());
        refresh_requested_.store(true);
        metrics_.increment_counter("cb_0015_topology_polls");
        return;
    }
    if (frame.iface == wire::IFACE_SESSION && frame.meth == 0x0004) {
        int64_t now_ms = platform_->monotonic_ms();
        if (host_state() == HostState::Ready && (now_ms - last_0015_mono_ms_.load()) > 1200) {
            last_0015_mono_ms_.store(now_ms);
            refresh_requested_.store(true);
        }
        return;
    }

    // 4. Real-time 0x0046 strip feedback (Fader, Mute, Solo, Select, Rec LED) gated by P0-1 SubscriptionRegistry!
    if (frame.iface == wire::IFACE_ENGINE && frame.meth == 0x0046) {
        auto fb = wire::parse_feedback_0046(frame.payload);
        if (!fb.has_value()) return;
        const int64_t now_ms = platform_->monotonic_ms();
        {
            std::lock_guard<std::mutex> lk(raw_cb_mu_);
            if (recent_cb_events_.size() >= 256) {
                recent_cb_events_.erase(recent_cb_events_.begin(), recent_cb_events_.begin() + 64);
            }
            recent_cb_events_.push_back({fb->slot, fb->prim, fb->val, now_ms});
        }
        auto decision = topology_.evaluate_inbound_slot_callback(fb->slot);
        if (!decision.forward_to_bridge || !decision.track.has_value()) {
            return;
        }
        if (decision.slot_kind == StripSlotKind::Fader) {
            if (fb->prim == 0 && fb->val <= 1023) {
                float norm = std::clamp(static_cast<float>(fb->val) / 1023.0f, 0.0f, 1.0f);
                std::string lbl = label_for_fader_index(static_cast<uint16_t>(fb->val));
                topology_.update_track_live_fader(*decision.track, norm, lbl);
                HostFeedbackEvent ev;
                ev.kind = HostFeedbackEvent::Kind::FaderChanged;
                ev.track = *decision.track;
                ev.value_norm = norm;
                ev.display_text = std::move(lbl);
                ev.event_mono_ms = now_ms;
                emit_feedback(ev);
            } else if (fb->prim == 7 && fb->val <= 1) {
                bool on = (fb->val != 0);
                topology_.update_track_live_switch(*decision.track, "mute", on);
                HostFeedbackEvent ev;
                ev.kind = HostFeedbackEvent::Kind::SwitchChanged;
                ev.track = *decision.track;
                ev.switch_name = "mute";
                ev.bool_value = on;
                ev.event_mono_ms = now_ms;
                emit_feedback(ev);
            }
        } else if (fb->val <= 1 && (fb->prim == 1 || fb->prim == 0)) {
            std::string sw;
            if (decision.slot_kind == StripSlotKind::Solo) sw = "solo";
            else if (decision.slot_kind == StripSlotKind::Select) sw = "select";
            else if (decision.slot_kind == StripSlotKind::RecordLed) sw = "rec";
            if (!sw.empty()) {
                bool on = (fb->val != 0);
                topology_.update_track_live_switch(*decision.track, sw, on);
                HostFeedbackEvent ev;
                ev.kind = HostFeedbackEvent::Kind::SwitchChanged;
                ev.track = *decision.track;
                ev.switch_name = sw;
                ev.bool_value = on;
                ev.event_mono_ms = now_ms;
                emit_feedback(ev);
            }
        }
        return;
    }

    // 5. 0x008D meter visibility delta
    if (frame.iface == wire::IFACE_ENGINE && frame.meth == 0x008D) {
        auto delta = wire::parse_meter_map_008d(frame.payload);
        meter_engine_.apply_008d_delta(delta, platform_->monotonic_ms());
        return;
    }

    // 6. Lightweight diagnostic capture of non-fader/non-TSIL node/session callbacks (e.g. when S1 banks/nudges)
    if (frame.iface != wire::IFACE_ENGINE || (frame.meth != 0x0046 && frame.meth != 0x0000 && frame.meth != 0x008D)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "if=0x%08X m=0x%04X len=%zu", frame.iface, frame.meth, frame.payload.size());
        std::lock_guard<std::mutex> lk(state_mu_);
        if (recent_node_callbacks_.size() >= 16) recent_node_callbacks_.erase(recent_node_callbacks_.begin());
        recent_node_callbacks_.emplace_back(buf);
    }
}

void EuDOFEngine::set_feedback_callback(FeedbackCb cb) {
    std::lock_guard<std::mutex> lk(state_mu_);
    feedback_cb_ = std::move(cb);
}

HostState EuDOFEngine::host_state() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return host_state_;
}

IdentitySnapshot EuDOFEngine::identity() const {
    return topology_.identity();
}

std::vector<TrackSnapshot> EuDOFEngine::tracks() const {
    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        return dry_tracks_;
    }
    return topology_.tracks_snapshot();
}

std::string EuDOFEngine::session_name() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return session_name_;
}

bool EuDOFEngine::acquire_strip(const TrackKey& track, const std::string& consumer_id) {
    bool need_0014 = false;
    bool need_006f = false;
    auto slot = topology_.acquire_strip_consumer(track, consumer_id, need_0014, need_006f);
    if (!slot.has_value()) return false;

    if (!dry_run_) {
        std::string err;
        if (need_0014) {
            // Bind Fader/Mute (6), Solo (9), Select (10), Record LED (12) on the SAME local_proc_id!
            const std::pair<uint32_t, uint32_t> strip_fns[4] = {
                {wire::P23_VOLUME_FADER, slot->fader_local_slot},
                {wire::P23_SOLO, slot->solo_local_slot},
                {wire::P23_SELECT, slot->select_local_slot},
                {12u, slot->rec_local_slot}
            };
            for (const auto& [fn, lslot] : strip_fns) {
                auto r14 = rpc_call(
                    wire::build_assign_surface_0014(
                        pt_node_id_, track.handle_id, track.handle_gen, our_node_id_,
                        slot->local_proc_id, slot->local_proc_gen, fn, lslot,
                        "EuDOF/Strip/" + std::to_string(track.handle_id) + "/" + std::to_string(fn)),
                    wire::IFACE_NODE, 0x0014);
                if (!r14.has_value() && fn == wire::P23_VOLUME_FADER) return false;
            }
        }
        if (need_006f) {
            wire_send_tcp(wire::build_processor_attr_006f(
                              pt_node_id_, track.handle_id, track.handle_gen, our_node_id_,
                              slot->local_proc_id, 0x0B, 1, slot->local_proc_gen), err);
        }

        // Ensure reused Main (63) AND GR (73) meter assignments & subscribe via 0x0087!
        auto id = topology_.identity();
        std::vector<std::pair<uint32_t, uint32_t>> to_sub_pairs;
        for (uint32_t mfn : {wire::P23_METER_MAIN, wire::P23_METER_GR}) {
            MeterKey mk{id.conn_epoch, id.session_instance_id, track.handle_id, track.handle_gen, track.guid, mfn};
            MeterAssignmentRecord mrec;
            bool newly = false;
            bool mok = meter_engine_.ensure_assignment(
                mk,
                [&](uint32_t loc_proc, uint32_t loc_slot) {
                    topology_.register_known_meter_slot(loc_slot);
                    topology_.register_known_meter_slot(loc_proc);
                    auto rep = rpc_call(
                        wire::build_assign_surface_0014(
                            pt_node_id_, track.handle_id, track.handle_gen, our_node_id_,
                            loc_proc, 1, mfn, loc_slot,
                            "EuDOF/Meter/" + std::to_string(track.handle_id) + "/" + std::to_string(mfn)),
                        wire::IFACE_NODE, 0x0014);
                    return rep.has_value() ? wire::parse_0014_reply(rep->payload) : wire::AssignResult0014{};
                },
                mrec, newly);
            if (mok) {
                topology_.register_known_meter_slot(mrec.local_slot_id);
                topology_.register_known_meter_slot(mrec.local_proc_id);
                meter_engine_.set_strip_visibility(mk, true);
                wire_send_tcp(wire::build_processor_attr_006f(
                                  pt_node_id_, track.handle_id, track.handle_gen, our_node_id_,
                                  mrec.local_proc_id, 0x0B, 1, 1), err);
                if (!mrec.subscribed_0087) {
                    meter_engine_.set_subscribed_0087(mk, true);
                    to_sub_pairs.emplace_back(mrec.meter_id, mrec.meter_gen);
                    std::lock_guard<std::mutex> lk(live_meter_mu_);
                    if (std::find(active_live_meters_.begin(), active_live_meters_.end(), mk) == active_live_meters_.end()) {
                        active_live_meters_.push_back(mk);
                    }
                }
            }
        }
        if (!to_sub_pairs.empty()) {
            wire_send_tcp(wire::build_meter_sub_0087(our_node_id_, {}, to_sub_pairs), err);
        }
    }
    return true;
}

void EuDOFEngine::refresh_strip_values(const TrackKey& track) {
    if (dry_run_) return;
    auto rb = read_fader_live_002f(track);
    if (rb.ok) {
        topology_.update_track_live_fader(track, static_cast<float>(rb.index) / 1023.0f, rb.label);
    }
    if (auto solo_st = read_strip_led_live_002f(track, wire::PT_ROLE_SOLO); solo_st.has_value()) {
        topology_.update_track_live_switch(track, "solo", *solo_st);
    }
    if (auto sel_st = read_strip_led_live_002f(track, wire::PT_ROLE_SELECT); sel_st.has_value()) {
        topology_.update_track_live_switch(track, "select", *sel_st);
    }
    if (auto rec_st = read_strip_led_live_002f(track, wire::PT_ROLE_RECORD_LED); rec_st.has_value()) {
        topology_.update_track_live_switch(track, "rec", *rec_st);
    }
}

bool EuDOFEngine::release_strip(const TrackKey& track, const std::string& consumer_id) {
    uint32_t proc_id = 0;
    bool need_off = false;
    bool ok = topology_.release_strip_consumer(track, consumer_id, proc_id, need_off);
    if (ok && !dry_run_ && need_off) {
        std::string err;
        if (proc_id != 0) {
            wire_send_tcp(wire::build_processor_attr_006f(
                              pt_node_id_, track.handle_id, track.handle_gen, our_node_id_, proc_id, 0x0B, 0, 1), err);
        }
        // Cleanly unsubscribe hidden track's meters (0x0087 remove + 0x006F OFF on meter proc) while
        // KEEPING the 0x0014 assignment cached in MeterEngine for zero-allocation reuse when banking back!
        auto id = topology_.identity();
        std::vector<std::pair<uint32_t, uint32_t>> to_unsub_pairs;
        for (uint32_t mfn : {wire::P23_METER_MAIN, wire::P23_METER_GR}) {
            MeterKey mk{id.conn_epoch, id.session_instance_id, track.handle_id, track.handle_gen, track.guid, mfn};
            auto mrec = meter_engine_.get_record(mk);
            if (!mrec.has_value() || !mrec->subscribed_0087) continue;
            meter_engine_.set_strip_visibility(mk, false);
            meter_engine_.set_subscribed_0087(mk, false);
            wire_send_tcp(wire::build_processor_attr_006f(
                              pt_node_id_, track.handle_id, track.handle_gen, our_node_id_,
                              mrec->local_proc_id, 0x0B, 0, 1), err);
            to_unsub_pairs.emplace_back(mrec->meter_id, mrec->meter_gen);
            std::lock_guard<std::mutex> lk(live_meter_mu_);
            active_live_meters_.erase(
                std::remove(active_live_meters_.begin(), active_live_meters_.end(), mk),
                active_live_meters_.end());
        }
        if (!to_unsub_pairs.empty()) {
            wire_send_tcp(wire::build_meter_sub_0087(our_node_id_, to_unsub_pairs, {}), err);
        }
    }
    return ok;
}

void EuDOFEngine::notify_bank_leftmost(const TrackKey& leftmost_track, uint32_t bank_width) {
    if (dry_run_ || leftmost_track.handle_id == 0) return;
    if (should_suppress_bank_link_write()) return;  // M4 Coexistence: yield 0x71 Bank-Link master to Avid S1/EuControl!
    std::string pid;
    auto rpid = rpc_call(wire::build_get_proc_str_attr_0018(
                             pt_node_id_, leftmost_track.handle_id, leftmost_track.handle_gen, wire::ATTR_PROC_PID),
                         wire::IFACE_ENGINE, 0x0018, 1500);
    if (rpid.has_value()) {
        pid = wire::parse_utf16be_len_prefixed_reply(rpid->payload);
    }
    if (pid.empty()) pid = leftmost_track.guid;
    if (pid.empty()) return;

    std::string err;
    // Publish leftmost bank track PID (Node attr 0x71) + strip count (0x45) + surface focus (0x46)
    wire_send_tcp(wire::build_node_str_attr_0013(wire::ATTR_NODE_LEFTMOST_BANK, pid), err);
    wire_send_tcp(wire::build_processor_attr_006f(
                      pt_node_id_, leftmost_track.handle_id, leftmost_track.handle_gen,
                      our_node_id_, 1, 0x45, bank_width, 1), err);
    wire_send_tcp(wire::build_processor_attr_006f(
                      pt_node_id_, leftmost_track.handle_id, leftmost_track.handle_gen,
                      our_node_id_, 1, 0x46, 1, 1), err);
}

std::optional<ControlHandle> EuDOFEngine::resolve_track_control(
    const TrackKey& track, uint32_t p23, std::optional<uint32_t> pt_role) const {
    auto ts = topology_.find_track_by_key(track);
    if (!ts.has_value()) return std::nullopt;
    if (pt_role.has_value()) {
        auto rit = ts->roles.find(*pt_role);
        if (rit != ts->roles.end()) return rit->second;
    }
    auto pit = ts->p23_map.find(p23);
    if (pit != ts->p23_map.end()) return pit->second;
    return std::nullopt;
}

std::optional<bool> EuDOFEngine::read_strip_led_live_002f(const TrackKey& track, uint32_t pt_role) {
    if (dry_run_) return std::nullopt;
    auto ctrl = resolve_track_control(track, 0, pt_role);
    if (!ctrl.has_value()) return std::nullopt;
    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) return std::nullopt;
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);
    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, ctrl->handle_id, ctrl->handle_gen,
                            our_node_id_, ctrl->node_type, 0, *sl),
                        wire::IFACE_ENGINE, 0x002F);
    std::string uerr;
    if (!wire_send_tcp(wire::build_unbind_control_0088(
                           pt_node_id_, ctrl->handle_id, ctrl->handle_gen, our_node_id_, *sl), uerr)) {
        guard.mark_unsafe();
    }
    if (!r2f.has_value()) return std::nullopt;
    return wire::decode_strip_led_002f_reply(r2f->payload);
}

std::optional<std::pair<uint32_t, uint32_t>> EuDOFEngine::resolve_subblock_live(
    uint32_t parent_hid, uint32_t parent_gen, uint32_t mode_or_slot, int retries, int retry_delay_ms) {
    for (int attempt = 0; attempt < std::max(1, retries); ++attempt) {
        auto r57 = rpc_call(wire::build_resolve_subblock_0057(pt_node_id_, parent_hid, parent_gen, mode_or_slot),
                            wire::IFACE_ENGINE, 0x0057);
        if (!r57.has_value()) return std::nullopt;
        auto sb = wire::parse_resolve_subblock_0057(r57->payload);
        if (sb.ok) return std::make_pair(sb.handle_id, sb.handle_gen);
        if (sb.e_pending && attempt < retries - 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(retry_delay_ms));
            continue;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

uint32_t EuDOFEngine::get_subblock_param_count_live(uint32_t blk_hid, uint32_t blk_gen) {
    auto r2b = rpc_call(wire::build_get_subblock_param_count_002b(pt_node_id_, blk_hid, blk_gen),
                        wire::IFACE_ENGINE, 0x002B);
    if (!r2b.has_value()) return 0;
    return wire::parse_002b_param_count(r2b->payload);
}

bool EuDOFEngine::bind_subblock_params_live(uint32_t blk_hid, uint32_t blk_gen, uint32_t num_slots,
                                            std::vector<wire::SubblockSlot0041>& slots_out,
                                            std::vector<uint8_t>* raw_out,
                                            bool activate) {
    uint32_t step = std::max<uint32_t>(32u, num_slots + 8u);
    auto base_opt = allocator_.allocate(step, SlotPoolKind::EphemeralTemp);
    if (!base_opt.has_value()) return false;
    ScopedTempSlot guard(allocator_, *base_opt, step);
    topology_.register_known_aux_range(*base_opt, step);

    auto r41 = rpc_call(wire::build_bind_subblock_0041(
                            pt_node_id_, blk_hid, blk_gen, our_node_id_, num_slots, *base_opt),
                        wire::IFACE_ENGINE, 0x0041);
    if (!r41.has_value()) return false;
    if (activate) {
        std::string aerr;
        wire_send_tcp(wire::build_activate_subblock_0046(
                          pt_node_id_, blk_hid, blk_gen, our_node_id_, *base_opt, wire_seq_.fetch_add(1)), aerr);
    }
    if (raw_out) *raw_out = r41->payload;
    slots_out = wire::parse_0041_slots(r41->payload, pt_node_id_);
    return true;
}

std::optional<wire::TsilUpdate> EuDOFEngine::nudge_knob_live(uint32_t param_hid, uint32_t param_gen,
                                                             int32_t delta, uint32_t tsil_id) {
    uint32_t key = (tsil_id != 0) ? tsil_id : param_hid;
    {
        std::lock_guard<std::mutex> lk(tsil_mu_);
        tsil_cache_.erase(key);
    }
    std::string err;
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, param_hid, param_gen, our_node_id_, 1u, 1u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    {
        std::lock_guard<std::mutex> lk(tsil_mu_);
        tsil_cache_.erase(key);
    }
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, param_hid, param_gen, our_node_id_,
                      static_cast<uint32_t>(delta), 0u, 2u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, param_hid, param_gen, our_node_id_, 0u, 1u, 1u, wire_seq_.fetch_add(1)), err);

    std::unique_lock<std::mutex> lk(tsil_mu_);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    tsil_cv_.wait_until(lk, deadline, [&]() { return tsil_cache_.count(key) > 0; });
    auto it = tsil_cache_.find(key);
    if (it != tsil_cache_.end()) return it->second;
    return std::nullopt;
}

bool EuDOFEngine::confirm_assign_handle_live(const TrackKey& track, uint32_t hid, uint32_t gen) {
    auto tok = topology_.issue_token(track, hid, gen, 0, /*require_exact_topology_rev=*/true);
    if (!topology_.validate_token(tok).valid) return false;
    std::string err;
    bool ok1 = wire_send_tcp(wire::build_control_value_0046(
                                 pt_node_id_, hid, gen, our_node_id_, 1u, 2u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    bool ok2 = wire_send_tcp(wire::build_control_value_0046(
                                 pt_node_id_, hid, gen, our_node_id_, 0u, 2u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    return ok1 && ok2;
}

EuDOFEngine::CachedPanAxes EuDOFEngine::resolve_pan_axes_live(const TrackKey& track) {
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        auto it = pan_axes_cache_.find(track);
        if (it != pan_axes_cache_.end() && it->second.resolved) return it->second;
    }
    CachedPanAxes res;
    res.resolved = true;
    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return res;

    auto sb = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 5u, 6, 80);
    if (!sb.has_value()) return res;

    std::vector<wire::SubblockSlot0041> slots;
    if (!bind_subblock_params_live(sb->first, sb->second, 16, slots, nullptr, /*activate=*/true)) return res;

    for (const auto& sl : slots) {
        std::string low = sl.name;
        std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (low.empty()) continue;
        ControlHandle h{sl.handle_id, sl.handle_gen, 7, 0};
        if (low == "pan" || low == "front" || low == "front pan" || low == "left pan" ||
            (!res.pan_primary.has_value() && low.find("pan") != std::string::npos && low.find("rear") == std::string::npos)) {
            if (!res.pan_primary.has_value()) res.pan_primary = h;
        }
        if (low == "front/rear" || low == "front/rear pan" || low == "f/r" || low.find("front/rear") != std::string::npos) {
            if (!res.front_rear.has_value()) res.front_rear = h;
        }
        if (low == "height" || low.find("height") != std::string::npos) {
            if (!res.height_z.has_value()) res.height_z = h;
        }
    }
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        pan_axes_cache_[track] = res;
    }
    return res;
}

bool EuDOFEngine::begin_fader_touch(const std::string& device_id, uint64_t gesture_id,
                                    const TrackKey& track, bool capacitive) {
    TouchLease lease;
    if (!topology_.begin_touch(device_id, gesture_id, track, capacitive, platform_->monotonic_ms(), lease)) {
        return false;
    }
    auto ctrl = resolve_track_control(track, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER);
    uint32_t target_hid = ctrl ? ctrl->handle_id : track.handle_id;
    uint32_t target_gen = ctrl ? ctrl->handle_gen : track.handle_gen;

    QueuedWriteItem item;
    item.gesture_id = gesture_id;
    item.kind = QueueItemKind::TouchBegin;
    item.idempotency = WriteIdempotency::NonIdempotent;
    item.token = lease.token;
    item.token.target_hid = target_hid;
    item.token.target_gen = target_gen;
    item.enqueued_mono_ms = platform_->monotonic_ms();
    item.wire_frame = wire::build_control_value_0046(
        pt_node_id_, target_hid, target_gen, our_node_id_, 1, 1, 1, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(item));
    return true;
}

bool EuDOFEngine::set_fader_norm(const std::string& device_id, uint64_t gesture_id,
                                 const TrackKey& track, float norm_0_to_1) {
    if (!topology_.can_device_write_fader(device_id, track, gesture_id)) {
        return false;
    }
    // Auto-start non-capacitive touch if device (e.g. basic phone OSC slider) sent fader without explicit /touch 1!
    if (!topology_.has_active_touch_by(device_id, track)) {
        begin_fader_touch(device_id, gesture_id, track, /*capacitive=*/false);
    } else {
        topology_.refresh_touch_activity(device_id, track, platform_->monotonic_ms());
    }

    auto ctrl = resolve_track_control(track, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER);
    uint32_t target_hid = ctrl ? ctrl->handle_id : track.handle_id;
    uint32_t target_gen = ctrl ? ctrl->handle_gen : track.handle_gen;

    float clamped = std::clamp(norm_0_to_1, 0.0f, 1.0f);
    uint32_t idx = static_cast<uint32_t>(std::lround(clamped * 1023.0f));
    auto tok = topology_.issue_token(track, target_hid, target_gen);

    QueuedWriteItem item;
    item.gesture_id = gesture_id;
    item.coalesce_key = "fader:" + track.guid;
    item.kind = QueueItemKind::ContinuousValue;
    item.idempotency = WriteIdempotency::IdempotentCoalescable;
    item.token = tok;
    item.enqueued_mono_ms = platform_->monotonic_ms();
    item.wire_frame = wire::build_control_value_0046(
        pt_node_id_, target_hid, target_gen, our_node_id_, idx, 0, 1, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(item));

    if (dry_run_) {
        std::string txt = format_fader_db(clamped);
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            for (auto& t : dry_tracks_) {
                if (t.key == track) {
                    t.fader_norm = clamped;
                    t.fader_text = txt;
                    break;
                }
            }
        }
        HostFeedbackEvent ev;
        ev.kind = HostFeedbackEvent::Kind::FaderChanged;
        ev.track = track;
        ev.value_norm = clamped;
        ev.display_text = txt;
        ev.event_mono_ms = platform_->monotonic_ms();
        emit_feedback(ev);
    }
    return true;
}

bool EuDOFEngine::end_fader_touch(const std::string& device_id, uint64_t gesture_id, const TrackKey& track) {
    auto dec = topology_.end_touch(device_id, gesture_id, track);
    if (!dec.send_wire_touch_off) {
        return dec.host_reconcile_needed;
    }
    auto ctrl = resolve_track_control(track, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER);
    uint32_t target_hid = ctrl ? ctrl->handle_id : track.handle_id;
    uint32_t target_gen = ctrl ? ctrl->handle_gen : track.handle_gen;

    QueuedWriteItem item;
    item.gesture_id = gesture_id;
    item.kind = QueueItemKind::TouchEnd;
    item.idempotency = WriteIdempotency::NonIdempotent;
    item.token = dec.token;
    item.enqueued_mono_ms = platform_->monotonic_ms();
    item.wire_frame = wire::build_control_value_0046(
        pt_node_id_, target_hid, target_gen, our_node_id_, 0, 1, 1, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(item));
    return true;
}

bool EuDOFEngine::set_pan_norm(const std::string&, uint64_t gesture_id, const TrackKey& track, float pan_neg1_to_1) {
    float clamped = std::clamp(pan_neg1_to_1, -1.0f, 1.0f);
    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& t : dry_tracks_) {
            if (t.key == track) { t.pan_norm = clamped; break; }
        }
        return true;
    }

    auto axes = resolve_pan_axes_live(track);
    if (!axes.pan_primary.has_value()) return false;
    auto h = *axes.pan_primary;
    uint32_t raw = static_cast<uint32_t>(std::lround(((clamped + 1.0f) * 0.5f) * 200.0f));
    auto tok = topology_.issue_token(track, h.handle_id, h.handle_gen);

    auto send_step = [&](QueueItemKind kind, uint32_t val, uint32_t et) {
        QueuedWriteItem item;
        item.gesture_id = gesture_id;
        item.coalesce_key = (kind == QueueItemKind::ContinuousValue) ? ("pan:" + track.guid) : "";
        item.kind = kind;
        item.idempotency = (kind == QueueItemKind::ContinuousValue) ? WriteIdempotency::IdempotentCoalescable
                                                                    : WriteIdempotency::NonIdempotent;
        item.token = tok;
        item.enqueued_mono_ms = platform_->monotonic_ms();
        item.wire_frame = wire::build_control_value_0046(
            pt_node_id_, h.handle_id, h.handle_gen, our_node_id_, val, et, 1, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(item));
    };
    send_step(QueueItemKind::TouchBegin, 1, 1);
    send_step(QueueItemKind::ContinuousValue, raw, 0);
    send_step(QueueItemKind::TouchEnd, 0, 1);
    return true;
}

bool EuDOFEngine::set_pan_3d(const std::string&, uint64_t gesture_id, const TrackKey& track,
                             float x, float y, float z) {
    auto tok = topology_.issue_token(track);
    if (!topology_.validate_token(tok).valid) return false;
    metrics_.increment_counter("pan3d_gestures_accepted");
    if (dry_run_) return true;

    // Surround / Atmos 2D/3D Panner: touch Front + Front/Rear mode-5 axes, write p23=56 (cy*101 + cx), and optional Height (z)!
    auto p2d = resolve_track_control(track, 56u);
    auto axes = resolve_pan_axes_live(track);
    if (p2d.has_value()) {
        uint32_t cx = static_cast<uint32_t>(std::lround(std::clamp((x + 1.0f) * 0.5f, 0.0f, 1.0f) * 100.0f));
        uint32_t cy = static_cast<uint32_t>(std::lround(std::clamp((y + 1.0f) * 0.5f, 0.0f, 1.0f) * 100.0f));
        uint32_t enc = cy * 101u + cx;
        auto push_frame = [&](uint32_t hid, uint32_t gen, uint32_t val, uint32_t et, QueueItemKind k) {
            QueuedWriteItem it;
            it.gesture_id = gesture_id;
            it.kind = k;
            it.idempotency = (k == QueueItemKind::ContinuousValue) ? WriteIdempotency::IdempotentCoalescable
                                                                   : WriteIdempotency::NonIdempotent;
            it.token = tok;
            it.enqueued_mono_ms = platform_->monotonic_ms();
            it.wire_frame = wire::build_control_value_0046(pt_node_id_, hid, gen, our_node_id_, val, et, 1, wire_seq_.fetch_add(1));
            send_queue_.enqueue(std::move(it));
        };
        if (axes.pan_primary) push_frame(axes.pan_primary->handle_id, axes.pan_primary->handle_gen, 1, 1, QueueItemKind::TouchBegin);
        if (axes.front_rear) push_frame(axes.front_rear->handle_id, axes.front_rear->handle_gen, 1, 1, QueueItemKind::TouchBegin);
        push_frame(p2d->handle_id, p2d->handle_gen, enc, 0, QueueItemKind::ContinuousValue);
        if (axes.front_rear) push_frame(axes.front_rear->handle_id, axes.front_rear->handle_gen, 0, 1, QueueItemKind::TouchEnd);
        if (axes.pan_primary) push_frame(axes.pan_primary->handle_id, axes.pan_primary->handle_gen, 0, 1, QueueItemKind::TouchEnd);
    }
    if (axes.height_z.has_value()) {
        uint32_t cz = static_cast<uint32_t>(std::lround(std::clamp(z, 0.0f, 1.0f) * 100.0f));
        auto push_z = [&](uint32_t val, uint32_t et, QueueItemKind k) {
            QueuedWriteItem it;
            it.gesture_id = gesture_id;
            it.kind = k;
            it.token = tok;
            it.enqueued_mono_ms = platform_->monotonic_ms();
            it.wire_frame = wire::build_control_value_0046(
                pt_node_id_, axes.height_z->handle_id, axes.height_z->handle_gen, our_node_id_, val, et, 1, wire_seq_.fetch_add(1));
            send_queue_.enqueue(std::move(it));
        };
        push_z(1, 1, QueueItemKind::TouchBegin);
        push_z(cz, 0, QueueItemKind::ContinuousValue);
        push_z(0, 1, QueueItemKind::TouchEnd);
    }
    return true;
}

bool EuDOFEngine::set_track_switch(const std::string&, const TrackKey& track, const std::string& sw_name, bool on) {
    uint32_t event_type = 0;
    std::optional<ControlHandle> ctrl;
    if (sw_name == "mute") {
        ctrl = resolve_track_control(track, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER);
        event_type = 7;
    } else if (sw_name == "solo") {
        ctrl = resolve_track_control(track, wire::P23_SOLO, wire::PT_ROLE_SOLO);
    } else if (sw_name == "select") {
        ctrl = resolve_track_control(track, wire::P23_SELECT, wire::PT_ROLE_SELECT);
    } else if (sw_name == "rec") {
        ctrl = resolve_track_control(track, wire::P23_RECORD_ARM, wire::PT_ROLE_RECORD_ARM);
    }
    uint32_t target_hid = ctrl ? ctrl->handle_id : track.handle_id;
    uint32_t target_gen = ctrl ? ctrl->handle_gen : track.handle_gen;

    auto tok = topology_.issue_token(track, target_hid, target_gen);
    QueuedWriteItem press;
    press.kind = QueueItemKind::GenericWrite;
    press.idempotency = WriteIdempotency::NonIdempotent;
    press.token = tok;
    press.enqueued_mono_ms = platform_->monotonic_ms();
    press.hold_after_ms = 25;  // Pro Tools ignores 0ms press+release bursts in the same TCP packet!
    press.wire_frame = wire::build_control_value_0046(
        pt_node_id_, target_hid, target_gen, our_node_id_, 1u, event_type, 1, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(press));

    QueuedWriteItem rel;
    rel.kind = QueueItemKind::GenericWrite;
    rel.idempotency = WriteIdempotency::NonIdempotent;
    rel.token = tok;
    rel.enqueued_mono_ms = platform_->monotonic_ms();
    rel.wire_frame = wire::build_control_value_0046(
        pt_node_id_, target_hid, target_gen, our_node_id_, 0u, event_type, 1, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(rel));

    if (dry_run_) {
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            for (auto& t : dry_tracks_) {
                if (t.key == track) {
                    if (sw_name == "mute") t.mute = on;
                    else if (sw_name == "solo") t.solo = on;
                    else if (sw_name == "select") t.selected = on;
                    else if (sw_name == "rec") t.rec_arm = on;
                    break;
                }
            }
        }
        HostFeedbackEvent ev;
        ev.kind = HostFeedbackEvent::Kind::SwitchChanged;
        ev.track = track;
        ev.switch_name = sw_name;
        ev.bool_value = on;
        ev.event_mono_ms = platform_->monotonic_ms();
        emit_feedback(ev);
    }
    return true;
}

bool EuDOFEngine::set_transport(const std::string&, const std::string& cmd, bool on) {
    if (dry_run_) {
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            if (cmd == "play" && on) {
                transport_state_["play"] = true;
                transport_state_["stop"] = false;
            } else if (cmd == "stop" && on) {
                transport_state_["play"] = false;
                transport_state_["record"] = false;
                transport_state_["stop"] = true;
            } else {
                transport_state_[cmd] = on;
            }
        }
        HostFeedbackEvent ev;
        ev.kind = HostFeedbackEvent::Kind::TransportChanged;
        ev.switch_name = cmd;
        ev.bool_value = on;
        ev.event_mono_ms = platform_->monotonic_ms();
        emit_feedback(ev);
        return true;
    }

    ControlHandle h{};
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        auto it = transport_cmds_.find(cmd);
        if (it == transport_cmds_.end()) return false;
        h = it->second;
    }
    if (!on) return true;  // Transport buttons are momentary trigger pulses
    auto tok = topology_.issue_token(TrackKey{}, h.handle_id, h.handle_gen);
    QueuedWriteItem press;
    press.kind = QueueItemKind::GenericWrite;
    press.idempotency = WriteIdempotency::NonIdempotent;
    press.token = tok;
    press.enqueued_mono_ms = platform_->monotonic_ms();
    press.hold_after_ms = 30;  // Momentary hold so Pro Tools reliably fires Transport Play/Stop/Record!
    press.wire_frame = wire::build_control_value_0046(
        pt_node_id_, h.handle_id, h.handle_gen, our_node_id_, 1u, 0, 1, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(press));

    QueuedWriteItem rel = press;
    rel.hold_after_ms = 0;
    rel.wire_frame = wire::build_control_value_0046(
        pt_node_id_, h.handle_id, h.handle_gen, our_node_id_, 0u, 0, 1, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(rel));
    return true;
}

// ============================================================================
// Advanced EUCON Core Features:
//   1. Automation Mode (role=19, 12-entry table)
//   2. Pan Readback (mode=5 + TSIL)
//   3. AAX Plugins (list, catalog, mount/unmount, bypass, window, params + TSIL)
//   4. Sends (A-J) & I/O Routing (list, options, assign with NO blind retry, level)
//   5. Full 1,211 Global Command Tree (enumerate + execute)
// ============================================================================

namespace {

std::string to_lower_copy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trim_copy(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

int parse_auto_mode_index(const std::string& mode_name_or_idx) {
    std::string low = to_lower_copy(trim_copy(mode_name_or_idx));
    if (low == "0" || low == "off") return 0;
    if (low == "1" || low == "read") return 1;
    if (low == "2" || low == "write") return 2;
    if (low == "3" || low == "touch") return 3;
    if (low == "4" || low == "latch") return 4;
    if (low == "5" || low == "touch/latch" || low == "touch_latch") return 5;
    return -1;
}

bool starts_with_slot_letter_space(const std::string& s, char letter_low) {
    return s.size() >= 3 && s[0] == letter_low && (s[1] == ' ' || s[1] == '\t') && s[2] != ' ';
}

}  // namespace

std::optional<std::string> EuDOFEngine::read_automation_mode(const TrackKey& track) {
    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (const auto& t : dry_tracks_) {
            if (t.key == track) return t.automation_mode.empty() ? "Read" : t.automation_mode;
        }
        return std::nullopt;
    }

    auto ctrl = resolve_track_control(track, 14u, wire::PT_ROLE_AUTO_MODE);
    if (!ctrl.has_value()) return std::nullopt;

    std::string aguid;
    std::vector<wire::ValueTableEntry> atbl;
    {
        std::lock_guard<std::mutex> lk(tables_mu_);
        aguid = auto_table_guid_;
        atbl = auto_table_;
    }
    if (aguid.empty() || atbl.empty()) return std::nullopt;

    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) return std::nullopt;
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);

    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, ctrl->handle_id, ctrl->handle_gen,
                            our_node_id_, ctrl->node_type ? ctrl->node_type : 13u, 14u, *sl),
                        wire::IFACE_ENGINE, 0x002F);
    std::string uerr;
    if (!wire_send_tcp(wire::build_unbind_control_0088(
                           pt_node_id_, ctrl->handle_id, ctrl->handle_gen, our_node_id_, *sl), uerr)) {
        guard.mark_unsafe();
    }
    if (!r2f.has_value()) return std::nullopt;

    auto idx = wire::decode_enum_002f_reply(r2f->payload, aguid, static_cast<uint16_t>(atbl.size() - 1));
    if (!idx.has_value() || *idx >= atbl.size()) return std::nullopt;
    std::string lbl = trim_copy(atbl[*idx].long_label);
    if (lbl.empty()) lbl = trim_copy(atbl[*idx].med_label);
    if (!lbl.empty()) topology_.update_track_live_auto_mode(track, lbl);
    return lbl.empty() ? std::nullopt : std::optional<std::string>(lbl);
}

AutoModeResult EuDOFEngine::set_automation_mode(const TrackKey& track, const std::string& mode_name_or_idx) {
    AutoModeResult res;
    int mode_idx = parse_auto_mode_index(mode_name_or_idx);
    if (mode_idx < 0 || mode_idx > 5) {
        res.status = "invalid_mode";
        return res;
    }
    static const char* kModeLabels[6] = {"Off", "Read", "Write", "Touch", "Latch", "Touch/Latch"};

    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (auto& t : dry_tracks_) {
            if (t.key == track) {
                t.automation_mode = kModeLabels[mode_idx];
                res.ok = true;
                res.status = "dry_run_confirmed";
                res.readback_index = mode_idx;
                res.readback_label = kModeLabels[mode_idx];
                return res;
            }
        }
        res.status = "track_not_found";
        return res;
    }

    auto ctrl = resolve_track_control(track, 14u, wire::PT_ROLE_AUTO_MODE);
    if (!ctrl.has_value()) {
        res.status = "unavailable";
        return res;
    }
    auto tok = topology_.issue_token(track, ctrl->handle_id, ctrl->handle_gen);
    if (!topology_.validate_token(tok).valid) {
        res.status = "stale_token";
        return res;
    }

    std::string err;
    if (!wire_send_tcp(wire::build_control_value_0046(
                           pt_node_id_, ctrl->handle_id, ctrl->handle_gen,
                           our_node_id_, static_cast<uint32_t>(mode_idx), 0u, 1u, wire_seq_.fetch_add(1)), err)) {
        res.status = "wire_send_failed";
        return res;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));

    std::string aguid;
    std::vector<wire::ValueTableEntry> atbl;
    {
        std::lock_guard<std::mutex> lk(tables_mu_);
        aguid = auto_table_guid_;
        atbl = auto_table_;
    }
    if (!aguid.empty() && !atbl.empty()) {
        auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
        if (sl.has_value()) {
            ScopedTempSlot guard(allocator_, *sl, 2);
            topology_.register_known_aux_range(*sl, 2);
            auto r2f = rpc_call(wire::build_bind_control_002f(
                                    pt_node_id_, ctrl->handle_id, ctrl->handle_gen,
                                    our_node_id_, ctrl->node_type ? ctrl->node_type : 13u, 14u, *sl),
                                wire::IFACE_ENGINE, 0x002F);
            std::string uerr;
            if (!wire_send_tcp(wire::build_unbind_control_0088(
                                   pt_node_id_, ctrl->handle_id, ctrl->handle_gen, our_node_id_, *sl), uerr)) {
                guard.mark_unsafe();
            }
            if (r2f.has_value()) {
                auto rb = wire::decode_enum_002f_reply(r2f->payload, aguid, static_cast<uint16_t>(atbl.size() - 1));
                if (rb.has_value()) {
                    res.readback_index = static_cast<int>(*rb);
                    res.readback_label = trim_copy(atbl[*rb].long_label);
                    res.ok = (*rb == static_cast<uint16_t>(mode_idx));
                    res.status = res.ok ? "protocol_readback_confirmed" : "protocol_readback_mismatch";
                    if (!res.readback_label.empty()) topology_.update_track_live_auto_mode(track, res.readback_label);
                    return res;
                }
            }
        }
    }
    res.status = "request_sent";
    return res;
}

std::vector<PluginParamInfo> EuDOFEngine::get_pan_params(const TrackKey& track) {
    std::vector<PluginParamInfo> out;
    if (dry_run_) {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = dry_pan_params_.find(track);
        if (it != dry_pan_params_.end()) return it->second;
        return out;
    }

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return out;
    auto rh_pan = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 5u, 6, 80);
    if (!rh_pan.has_value()) return out;

    uint32_t cnt = std::max<uint32_t>(16u, get_subblock_param_count_live(rh_pan->first, rh_pan->second));
    uint32_t nslots = std::min<uint32_t>(cnt, 64u);

    // Use ONE dedicated persistent slot_base for the active panner subblock per epoch, and cleanly
    // deactivate the previous panner subblock (Attr 0x0C = 0 -> 1) so Pro Tools reliably streams
    // live TSIL updates for BOTH Left and Right channels of the selected track!
    uint32_t prev_hid = 0, prev_gen = 0, slot_base = 0;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        if (pan_subblock_slot_base_ == 0) {
            auto b = allocator_.allocate(72u, SlotPoolKind::PersistentStrip);
            if (b.has_value()) {
                pan_subblock_slot_base_ = *b;
                topology_.register_known_aux_range(*b, 72u);
            }
        }
        slot_base = pan_subblock_slot_base_;
        prev_hid = active_pan_blk_hid_;
        prev_gen = active_pan_blk_gen_;
    }
    if (slot_base == 0) return out;

    // Clear any stale TSIL cache entries for this track's previous panner parameters so that
    // any parameter Pro Tools does not re-flood after 0x0041+0x0046 gets authoritative 0x002F readback!
    {
        std::vector<uint32_t> stale_ids;
        {
            std::lock_guard<std::mutex> plk(pan_watch_mu_);
            auto cit = cached_pan_params_.find(track);
            if (cit != cached_pan_params_.end()) {
                for (const auto& cp : cit->second) {
                    if (cp.tsil_id != 0) stale_ids.push_back(cp.tsil_id);
                    if (cp.handle_id != 0) stale_ids.push_back(cp.handle_id);
                }
            }
        }
        if (!stale_ids.empty()) {
            std::lock_guard<std::mutex> lk(tsil_mu_);
            for (uint32_t id : stale_ids) tsil_cache_.erase(id);
        }
    }

    if (prev_hid != 0) {
        std::string derr;
        wire_send_tcp(wire::build_surface_attr_0046(
                          pt_node_id_, prev_hid, prev_gen, our_node_id_, slot_base, 0x0Cu, 0u), derr);
    }

    auto r41 = rpc_call(wire::build_bind_subblock_0041(
                            pt_node_id_, rh_pan->first, rh_pan->second, our_node_id_, nslots, slot_base),
                        wire::IFACE_ENGINE, 0x0041);
    if (!r41.has_value()) return out;
    {
        std::string aerr;
        wire_send_tcp(wire::build_activate_subblock_0046(
                          pt_node_id_, rh_pan->first, rh_pan->second, our_node_id_, slot_base, wire_seq_.fetch_add(1)), aerr);
    }
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        active_pan_blk_hid_ = rh_pan->first;
        active_pan_blk_gen_ = rh_pan->second;
    }

    auto slots = wire::parse_0041_slots(r41->payload, pt_node_id_);
    std::this_thread::sleep_for(std::chrono::milliseconds(160));

    uint32_t trk_idx = 0;
    if (auto ts = topology_.find_track_by_key(track); ts.has_value()) trk_idx = ts->index;

    // Collect indices that did not receive a TSIL update so we can authoritatively cold-read them via 0x002F!
    std::vector<size_t> missing_tsil_indices;
    {
        std::lock_guard<std::mutex> lk(tsil_mu_);
        std::lock_guard<std::mutex> tlk(tables_mu_);
        for (const auto& s : slots) {
            if (s.name.empty()) continue;
            PluginParamInfo info;
            info.index = s.index;
            info.name = s.name;
            info.short_names = s.short_names;
            info.handle_id = s.handle_id;
            info.handle_gen = s.handle_gen;
            info.tsil_id = s.tsil_id;
            info.vt_guid = s.vt_guid;

            // Resolve exact table max_val & enum choices from Pro Tools' 0x0007 value tables!
            const std::vector<wire::ValueTableEntry>* tbl_ptr = nullptr;
            if (!s.vt_guid.empty()) {
                auto tit = all_tables_.find(s.vt_guid);
                if (tit != all_tables_.end() && !tit->second.empty()) {
                    tbl_ptr = &tit->second;
                    info.max_val = static_cast<uint32_t>(tit->second.size() - 1);
                    if (tit->second.size() <= 16) {
                        for (const auto& e : tit->second) {
                            std::string lbl = trim_copy(e.long_label);
                            if (lbl.empty()) lbl = trim_copy(e.med_label);
                            info.choices.push_back(std::move(lbl));
                        }
                    }
                }
            }
            if (info.max_val == 0) {
                std::string low = to_lower_copy(info.name);
                if (low.find("lfe") != std::string::npos) info.max_val = 1023;
                else if (low == "pan" || low == "front" || low == "rear" || low.find("front") != std::string::npos ||
                         low.find("rear") != std::string::npos || low.find("pan") != std::string::npos) info.max_val = 200;
                else info.max_val = 100;
            }

            auto it = (s.tsil_id != 0) ? tsil_cache_.find(s.tsil_id) : tsil_cache_.end();
            if (it == tsil_cache_.end()) it = tsil_cache_.find(s.handle_id);
            if (it != tsil_cache_.end()) {
                info.has_value = true;
                info.display = it->second.display;
                info.short_display = it->second.short_display;
                info.fval = it->second.fval;
                info.raw_int = (it->second.kind == wire::TsilUpdate::Kind::Float && info.max_val > 0)
                                   ? static_cast<uint32_t>(std::lround(std::clamp(it->second.fval, 0.0f, 1.0f) * static_cast<float>(info.max_val)))
                                   : it->second.raw_int;
            } else {
                missing_tsil_indices.push_back(out.size());
            }
            // Look up human-readable display string from 0x0007 table if TSIL sent index-only!
            if (info.has_value && info.display.empty() && tbl_ptr && info.raw_int < tbl_ptr->size()) {
                info.display = trim_copy((*tbl_ptr)[info.raw_int].long_label);
                if (info.display.empty()) info.display = trim_copy((*tbl_ptr)[info.raw_int].med_label);
            }
            out.push_back(std::move(info));
        }
    }

    // Authoritative 0x002F cold-readback for any panner parameter whose initial TSIL didn't flood!
    // Ensures BOTH Left & Right channels on Stereo Surround / Atmos tracks ALWAYS show 100% true Pro Tools values!
    for (size_t idx : missing_tsil_indices) {
        auto& p = out[idx];
        if (p.vt_guid.empty() || p.handle_id == 0) continue;
        auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
        if (!sl.has_value()) break;
        ScopedTempSlot guard(allocator_, *sl, 2);
        topology_.register_known_aux_range(*sl, 2);
        auto r2f = rpc_call(wire::build_bind_control_002f(
                                pt_node_id_, p.handle_id, p.handle_gen, our_node_id_, 7u, 0u, *sl),
                            wire::IFACE_ENGINE, 0x002F, 1500);
        std::string uerr;
        if (!wire_send_tcp(wire::build_unbind_control_0088(
                               pt_node_id_, p.handle_id, p.handle_gen, our_node_id_, *sl), uerr)) {
            guard.mark_unsafe();
        }
        if (r2f.has_value()) {
            uint16_t max_i = static_cast<uint16_t>(std::min<uint32_t>(p.max_val > 0 ? p.max_val : 1023u, 65535u));
            if (auto rb = wire::decode_enum_002f_reply(r2f->payload, p.vt_guid, max_i); rb.has_value()) {
                p.raw_int = *rb;
                p.has_value = true;
                std::lock_guard<std::mutex> tlk(tables_mu_);
                auto tit = all_tables_.find(p.vt_guid);
                if (tit != all_tables_.end() && p.raw_int < tit->second.size()) {
                    p.display = trim_copy(tit->second[p.raw_int].long_label);
                    if (p.display.empty()) p.display = trim_copy(tit->second[p.raw_int].med_label);
                }
            }
        }
    }

    // Disambiguate duplicate "LFE" names on Stereo Surround tracks (Pro Tools exposes "LFE" twice: Left & Right!)
    bool has_left_front = false, has_right_front = false;
    int lfe_count = 0;
    for (const auto& p : out) {
        std::string l = to_lower_copy(p.name);
        if (l == "left front") has_left_front = true;
        else if (l == "right front") has_right_front = true;
        else if (l == "lfe") ++lfe_count;
    }
    if (has_left_front && has_right_front && lfe_count >= 2) {
        int seen = 0;
        for (auto& p : out) {
            if (to_lower_copy(p.name) == "lfe") {
                p.name = (seen++ == 0) ? "Left LFE" : "Right LFE";
            }
        }
    }

    // Register watched panner parameters so live Pro Tools TSIL pushes stream straight to Web Panner!
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        cached_pan_params_[track] = out;
        for (const auto& p : out) {
            uint32_t key = (p.tsil_id != 0) ? p.tsil_id : p.handle_id;
            if (key != 0) {
                watched_pan_by_tsil_[key] = {track, trk_idx, p.name, p.handle_id, p.handle_gen,
                                             p.tsil_id, p.vt_guid, p.max_val};
            }
        }
    }
    return out;
}

bool EuDOFEngine::set_pan_2d_touch(const TrackKey& track, bool touch_on, const std::string& channel) {
    if (dry_run_) return true;
    std::vector<PluginParamInfo> params;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = cached_pan_params_.find(track);
        if (it != cached_pan_params_.end()) params = it->second;
    }
    if (params.empty()) params = get_pan_params(track);

    auto find_exact = [&](const std::string& target_low) -> const PluginParamInfo* {
        for (const auto& p : params) {
            if (to_lower_copy(p.name) == target_low) return &p;
        }
        return nullptr;
    };

    auto tok = topology_.issue_token(track);
    if (!topology_.validate_token(tok).valid) return false;

    auto send_t = [&](uint32_t hid, uint32_t gen) {
        QueuedWriteItem it;
        it.kind = touch_on ? QueueItemKind::TouchBegin : QueueItemKind::TouchEnd;
        it.idempotency = WriteIdempotency::NonIdempotent;
        it.token = tok;
        it.token.target_hid = hid;
        it.token.target_gen = gen;
        it.enqueued_mono_ms = platform_->monotonic_ms();
        it.wire_frame = wire::build_control_value_0046(
            pt_node_id_, hid, gen, our_node_id_,
            touch_on ? 1u : 0u, 1u, 1u, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(it));
    };

    // Stereo Surround / Atmos Object: touch Left or Right Front + Front/Rear directly!
    const auto* lf = find_exact("left front");
    const auto* lfr = find_exact("left front/rear");
    const auto* rf = find_exact("right front");
    const auto* rfr = find_exact("right front/rear");
    std::string ch = to_lower_copy(channel);
    if (lf && lfr && rf && rfr) {
        if (ch == "right") {
            send_t(rf->handle_id, rf->handle_gen);
            send_t(rfr->handle_id, rfr->handle_gen);
        } else {
            send_t(lf->handle_id, lf->handle_gen);
            send_t(lfr->handle_id, lfr->handle_gen);
        }
        return true;
    }

    // Mono Surround: touch Front + Front/Rear (exact mode-5 handles!)
    const auto* f = find_exact("front");
    const auto* fr = find_exact("front/rear");
    if (f) send_t(f->handle_id, f->handle_gen);
    if (fr) send_t(fr->handle_id, fr->handle_gen);
    if (!f && !fr) {
        auto axes = resolve_pan_axes_live(track);
        if (axes.pan_primary) send_t(axes.pan_primary->handle_id, axes.pan_primary->handle_gen);
        if (axes.front_rear) send_t(axes.front_rear->handle_id, axes.front_rear->handle_gen);
    }
    return true;
}

bool EuDOFEngine::set_pan_2d_xy(const TrackKey& track, int32_t x_0_100, int32_t y_0_100,
                                bool auto_touch, const std::string& channel) {
    // Canonical coordinate convention: x=0 Left..100 Right, y=100 Front (top)..0 Rear (bottom).
    uint32_t cx = static_cast<uint32_t>(std::clamp(x_0_100, 0, 100));
    uint32_t cy = static_cast<uint32_t>(std::clamp(y_0_100, 0, 100));
    std::string ch = to_lower_copy(channel);

    if (dry_run_) {
        uint32_t trk_idx = 0;
        {
            std::lock_guard<std::mutex> slk(state_mu_);
            for (const auto& t : dry_tracks_) {
                if (t.key == track) { trk_idx = t.index; break; }
            }
        }
        std::vector<HostFeedbackEvent> evs;
        int64_t now_ms = platform_->monotonic_ms();
        {
            std::lock_guard<std::mutex> plk(pan_watch_mu_);
            auto it = dry_pan_params_.find(track);
            if (it != dry_pan_params_.end()) {
                auto emit_upd = [&](PluginParamInfo& p, uint32_t v) {
                    p.raw_int = v;
                    int sv = static_cast<int>(v) - 100;
                    p.display = std::to_string(sv);
                    HostFeedbackEvent ev;
                    ev.kind = HostFeedbackEvent::Kind::PanParamChanged;
                    ev.track = track; ev.track_index = trk_idx; ev.switch_name = p.name;
                    ev.raw_int = p.raw_int; ev.max_val = p.max_val; ev.display_text = p.display; ev.event_mono_ms = now_ms;
                    evs.push_back(std::move(ev));
                };
                bool is_st = false;
                for (const auto& p : it->second) {
                    if (to_lower_copy(p.name) == "left front") { is_st = true; break; }
                }
                if (is_st) {
                    std::string pfx = (ch == "right") ? "right " : "left ";
                    std::string opp = (ch == "right") ? "left " : "right ";
                    bool linked = false, inv_pan = false, inv_fr = false;
                    for (const auto& p : it->second) {
                        std::string l = to_lower_copy(p.name);
                        if (l == "link") linked = (p.raw_int != 0);
                        else if (l == "inverse pan") inv_pan = (p.raw_int != 0);
                        else if (l == "front/rear inverse") inv_fr = (p.raw_int != 0);
                    }
                    uint32_t x_raw = cx * 2u;
                    uint32_t y_raw = cy * 2u;
                    for (auto& p : it->second) {
                        std::string l = to_lower_copy(p.name);
                        if (l == pfx + "front") emit_upd(p, x_raw);
                        else if (l == pfx + "front/rear") emit_upd(p, y_raw);
                        else if (linked && l == opp + "front") emit_upd(p, inv_pan ? (200u - x_raw) : x_raw);
                        else if (linked && l == opp + "front/rear") emit_upd(p, inv_fr ? (200u - y_raw) : y_raw);
                    }
                } else {
                    for (auto& p : it->second) {
                        std::string l = to_lower_copy(p.name);
                        if (l == "front" || l == "pan" || l == "rear") emit_upd(p, cx * 2u);
                        else if (l == "front/rear") emit_upd(p, cy * 2u);
                    }
                }
            }
        }
        for (const auto& ev : evs) emit_feedback(ev);
        return true;
    }

    auto tok = topology_.issue_token(track);
    if (!topology_.validate_token(tok).valid) return false;

    std::vector<PluginParamInfo> params;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = cached_pan_params_.find(track);
        if (it != cached_pan_params_.end()) params = it->second;
    }
    if (params.empty()) params = get_pan_params(track);

    auto find_exact = [&](const std::string& target_low) -> const PluginParamInfo* {
        for (const auto& p : params) {
            if (to_lower_copy(p.name) == target_low) return &p;
        }
        return nullptr;
    };

    if (auto_touch) set_pan_2d_touch(track, true, channel);

    // 1. Stereo Surround / Stereo Atmos Object: write Left (or Right) Front & Front/Rear axes directly!
    //    Pro Tools natively applies Link / Inverse Pan / Rear Inverse / Front-Rear Inverse and pushes TSIL back!
    const auto* lf = find_exact("left front");
    const auto* lfr = find_exact("left front/rear");
    const auto* rf = find_exact("right front");
    const auto* rfr = find_exact("right front/rear");
    if (lf && lfr && rf && rfr) {
        const auto* px = (ch == "right") ? rf : lf;
        const auto* py = (ch == "right") ? rfr : lfr;
        uint32_t x_raw = static_cast<uint32_t>(std::lround((static_cast<double>(cx) / 100.0) * (px->max_val ? px->max_val : 200u)));
        uint32_t y_raw = static_cast<uint32_t>(std::lround((static_cast<double>(cy) / 100.0) * (py->max_val ? py->max_val : 200u)));
        auto enqueue_axis = [&](const PluginParamInfo* p, uint32_t val, const std::string& ckey) {
            QueuedWriteItem it;
            it.coalesce_key = ckey;
            it.kind = QueueItemKind::ContinuousValue;
            it.idempotency = WriteIdempotency::IdempotentCoalescable;
            it.token = tok;
            it.token.target_hid = p->handle_id;
            it.token.target_gen = p->handle_gen;
            it.enqueued_mono_ms = platform_->monotonic_ms();
            it.wire_frame = wire::build_control_value_0046(
                pt_node_id_, p->handle_id, p->handle_gen, our_node_id_,
                val, 0u, 1u, wire_seq_.fetch_add(1));
            send_queue_.enqueue(std::move(it));
        };
        enqueue_axis(px, x_raw, "panx:" + track.guid + ":" + ch);
        enqueue_axis(py, y_raw, "pany:" + track.guid + ":" + ch);
        if (auto_touch) {
            std::this_thread::sleep_for(std::chrono::milliseconds(35));
            set_pan_2d_touch(track, false, channel);
        }
        return true;
    }

    // 2. Mono Surround / Atmos Bed: write p23=56 with exact Pro Tools orientation (pt_cy=0 Front, pt_cy=100 Rear!)
    auto p2d = resolve_track_control(track, 56u);
    if (p2d.has_value()) {
        uint32_t pt_cy = 100u - cy;  // Verified by map712.log: cy=0 -> Front (+100), cy=100 -> Rear (-100)!
        uint32_t enc = pt_cy * 101u + cx;
        QueuedWriteItem it;
        it.coalesce_key = "pan2d:" + track.guid;
        it.kind = QueueItemKind::ContinuousValue;
        it.idempotency = WriteIdempotency::IdempotentCoalescable;
        it.token = tok;
        it.token.target_hid = p2d->handle_id;
        it.token.target_gen = p2d->handle_gen;
        it.enqueued_mono_ms = platform_->monotonic_ms();
        it.wire_frame = wire::build_control_value_0046(
            pt_node_id_, p2d->handle_id, p2d->handle_gen, our_node_id_,
            enc, 0u, 1u, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(it));
    } else {
        auto axes = resolve_pan_axes_live(track);
        if (axes.pan_primary.has_value()) {
            QueuedWriteItem it;
            it.coalesce_key = "pan:" + track.guid;
            it.kind = QueueItemKind::ContinuousValue;
            it.idempotency = WriteIdempotency::IdempotentCoalescable;
            it.token = tok;
            it.token.target_hid = axes.pan_primary->handle_id;
            it.token.target_gen = axes.pan_primary->handle_gen;
            it.enqueued_mono_ms = platform_->monotonic_ms();
            it.wire_frame = wire::build_control_value_0046(
                pt_node_id_, axes.pan_primary->handle_id, axes.pan_primary->handle_gen, our_node_id_,
                cx * 2u, 0u, 1u, wire_seq_.fetch_add(1));
            send_queue_.enqueue(std::move(it));
        } else {
            if (auto_touch) set_pan_2d_touch(track, false, channel);
            return false;
        }
    }
    if (auto_touch) {
        std::this_thread::sleep_for(std::chrono::milliseconds(35));
        set_pan_2d_touch(track, false, channel);
    }
    return true;
}

bool EuDOFEngine::set_pan_param_touch(const TrackKey& track, const std::string& param_name, bool touch_on) {
    if (dry_run_) return true;
    std::vector<PluginParamInfo> params;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = cached_pan_params_.find(track);
        if (it != cached_pan_params_.end()) params = it->second;
    }
    if (params.empty()) params = get_pan_params(track);

    std::string q = to_lower_copy(trim_copy(param_name));
    const PluginParamInfo* hit = nullptr;
    for (const auto& p : params) {
        if (to_lower_copy(p.name) == q) { hit = &p; break; }
    }
    if (!hit) {
        for (const auto& p : params) {
            if (!q.empty() && to_lower_copy(p.name).find(q) != std::string::npos) { hit = &p; break; }
        }
    }
    if (!hit) return false;

    auto tok = topology_.issue_token(track, hit->handle_id, hit->handle_gen);
    if (!topology_.validate_token(tok).valid) return false;

    QueuedWriteItem it;
    it.kind = touch_on ? QueueItemKind::TouchBegin : QueueItemKind::TouchEnd;
    it.idempotency = WriteIdempotency::NonIdempotent;
    it.token = tok;
    it.enqueued_mono_ms = platform_->monotonic_ms();
    it.wire_frame = wire::build_control_value_0046(
        pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_,
        touch_on ? 1u : 0u, 1u, 1u, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(it));
    return true;
}

PluginActionResult EuDOFEngine::set_pan_param_value(const TrackKey& track, const std::string& param_name,
                                                    uint32_t raw_val, bool auto_touch, bool allow_size_zero) {
    PluginActionResult res;
    std::string q = to_lower_copy(trim_copy(param_name));

    if (dry_run_) {
        uint32_t trk_idx = 0;
        {
            std::lock_guard<std::mutex> slk(state_mu_);
            for (const auto& t : dry_tracks_) {
                if (t.key == track) { trk_idx = t.index; break; }
            }
        }
        std::optional<HostFeedbackEvent> ev_opt;
        {
            std::lock_guard<std::mutex> plk(pan_watch_mu_);
            auto it = dry_pan_params_.find(track);
            if (it == dry_pan_params_.end()) { res.status = "track_not_found"; return res; }
            // Codex R2 Divergence guard when Size > 0 (respects Left/Right/Mono channel)
            if (q.find("div") != std::string::npos && !allow_size_zero) {
                std::string want_sz = "size";
                if (q.rfind("left ", 0) == 0) want_sz = "left size";
                else if (q.rfind("right ", 0) == 0) want_sz = "right size";
                for (const auto& p : it->second) {
                    if (to_lower_copy(p.name) == want_sz && p.raw_int > 0) {
                        res.ok = false;
                        res.status = "blocked_by_size";
                        res.detail = "Divergence is locked while " + p.name + " > 0 (" + p.display + ")";
                        return res;
                    }
                }
            }
            PluginParamInfo* hit_p = nullptr;
            for (auto& p : it->second) {
                if (to_lower_copy(p.name) == q) { hit_p = &p; break; }
            }
            if (!hit_p && !q.empty()) {
                for (auto& p : it->second) {
                    if (to_lower_copy(p.name).find(q) != std::string::npos) { hit_p = &p; break; }
                }
            }
            if (hit_p) {
                auto& p = *hit_p;
                res.plugin_name = p.name;
                res.before_display = p.display;
                uint32_t clamped = std::min(raw_val, p.max_val > 0 ? p.max_val : 100u);
                p.raw_int = clamped;
                if (clamped < p.choices.size()) {
                    p.display = p.choices[clamped];
                } else if (to_lower_copy(p.name).find("lfe") != std::string::npos) {
                    if (clamped == 0) p.display = "--";
                    else {
                        char b[24];
                        float db = -60.0f + (static_cast<float>(clamped) / 1023.0f) * 60.0f;
                        std::snprintf(b, sizeof(b), "%+.1f dB", db);
                        p.display = b;
                    }
                } else if (p.max_val == 200) {
                    p.display = std::to_string(static_cast<int>(clamped) - 100);
                } else {
                    p.display = std::to_string(clamped);
                }
                res.after_display = p.display;
                res.ok = true;
                res.status = "dry_run_confirmed";
                HostFeedbackEvent ev;
                ev.kind = HostFeedbackEvent::Kind::PanParamChanged;
                ev.track = track; ev.track_index = trk_idx; ev.switch_name = p.name;
                ev.raw_int = p.raw_int; ev.max_val = p.max_val; ev.display_text = p.display;
                ev.event_mono_ms = platform_->monotonic_ms();
                ev_opt = std::move(ev);
            }
        }
        if (ev_opt.has_value()) emit_feedback(*ev_opt);
        if (!res.ok && res.status.empty()) res.status = "parameter_not_found";
        return res;
    }

    std::vector<PluginParamInfo> params;
    {
        std::lock_guard<std::mutex> plk(pan_watch_mu_);
        auto it = cached_pan_params_.find(track);
        if (it != cached_pan_params_.end()) params = it->second;
    }
    if (params.empty()) params = get_pan_params(track);

    const PluginParamInfo* hit = nullptr;
    for (const auto& p : params) {
        if (to_lower_copy(p.name) == q) { hit = &p; break; }
    }
    if (!hit && !q.empty()) {
        std::vector<const PluginParamInfo*> ms;
        for (const auto& p : params) {
            if (to_lower_copy(p.name).find(q) != std::string::npos) ms.push_back(&p);
        }
        if (ms.size() == 1) hit = ms.front();
        else if (ms.size() > 1) { res.status = "ambiguous_parameter"; return res; }
    }
    if (!hit) { res.status = "parameter_not_found"; return res; }

    // Codex R2 guard: Size > 0 disables all 3 Divergence axes in Pro Tools — check matching channel Size (Left/Right/Mono)!
    std::string hit_low = to_lower_copy(hit->name);
    if (hit_low.find("div") != std::string::npos && !allow_size_zero) {
        std::string want_size = "size";
        if (hit_low.rfind("left ", 0) == 0) want_size = "left size";
        else if (hit_low.rfind("right ", 0) == 0) want_size = "right size";
        for (const auto& p : params) {
            if (to_lower_copy(p.name) == want_size) {
                std::string sd = trim_copy(p.display);
                if (p.raw_int > 0 || (!sd.empty() && sd != "0" && sd != "0%" && sd != "0.0%" && sd != "0.0")) {
                    res.ok = false;
                    res.status = "blocked_by_size";
                    res.detail = "Divergence is disabled while " + p.name + " > 0; Size was NOT modified.";
                    return res;
                }
            }
        }
    }

    uint32_t clamped = (hit->max_val > 0) ? std::min(raw_val, hit->max_val) : raw_val;
    auto tok = topology_.issue_token(track, hit->handle_id, hit->handle_gen);
    if (!topology_.validate_token(tok).valid) { res.status = "stale_token"; return res; }

    res.plugin_name = hit->name;
    res.before_display = hit->display;

    if (auto_touch) {
        QueuedWriteItem ton;
        ton.kind = QueueItemKind::TouchBegin;
        ton.idempotency = WriteIdempotency::NonIdempotent;
        ton.token = tok;
        ton.enqueued_mono_ms = platform_->monotonic_ms();
        ton.hold_after_ms = 15;
        ton.wire_frame = wire::build_control_value_0046(
            pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, 1u, 1u, 1u, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(ton));
    }

    QueuedWriteItem val_it;
    val_it.coalesce_key = auto_touch ? "" : ("panparam:" + track.guid + ":" + hit->name);
    val_it.kind = QueueItemKind::ContinuousValue;
    val_it.idempotency = WriteIdempotency::IdempotentCoalescable;
    val_it.token = tok;
    val_it.enqueued_mono_ms = platform_->monotonic_ms();
    val_it.hold_after_ms = auto_touch ? 25 : 0;
    val_it.wire_frame = wire::build_control_value_0046(
        pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, clamped, 0u, 1u, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(val_it));

    if (auto_touch) {
        QueuedWriteItem toff;
        toff.kind = QueueItemKind::TouchEnd;
        toff.idempotency = WriteIdempotency::NonIdempotent;
        toff.token = tok;
        toff.enqueued_mono_ms = platform_->monotonic_ms();
        toff.wire_frame = wire::build_control_value_0046(
            pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, 0u, 1u, 1u, wire_seq_.fetch_add(1));
        send_queue_.enqueue(std::move(toff));
    }

    res.ok = true;
    res.status = "request_sent";
    return res;
}

std::vector<PluginSlotInfo> EuDOFEngine::list_track_plugins(const TrackKey& track) {
    std::vector<PluginSlotInfo> plugins;
    if (dry_run_) return plugins;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return plugins;
    auto rh_ins = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 0u);
    if (!rh_ins.has_value()) return plugins;

    std::vector<wire::SubblockSlot0041> slots;
    if (!bind_subblock_params_live(rh_ins->first, rh_ins->second, 20u, slots)) return plugins;

    for (uint32_t idx = 0; idx < std::min<size_t>(10, slots.size()); ++idx) {
        const auto& sl = slots[idx];
        char letter_low = static_cast<char>('a' + idx);
        std::string primary = trim_copy(sl.name);
        std::string matched;
        if (starts_with_slot_letter_space(primary, letter_low)) {
            matched = primary;
        } else if (!(primary.size() == 1 && primary[0] == letter_low)) {
            if (starts_with_slot_letter_space(sl.initial_display, letter_low)) {
                matched = sl.initial_display;
            } else {
                for (const auto& sn : sl.short_names) {
                    if (starts_with_slot_letter_space(sn, letter_low)) {
                        matched = sn;
                        break;
                    }
                }
            }
        }
        if (matched.empty()) continue;

        std::string raw_pname = trim_copy(matched.substr(2));
        bool inactive = (!raw_pname.empty() && raw_pname.front() == '@');
        std::string pname = inactive ? trim_copy(raw_pname.substr(1)) : raw_pname;

        std::string aax_id;
        auto check_aax = [&](const std::string& c) {
            if (aax_id.empty() && !c.empty() && c != matched && c.find('.') != std::string::npos) {
                aax_id = c;
            }
        };
        check_aax(sl.name);
        check_aax(sl.initial_display);
        for (const auto& sn : sl.short_names) check_aax(sn);

        PluginSlotInfo entry;
        entry.slot_index = idx;
        entry.slot_letter = static_cast<char>('A' + idx);
        entry.plugin_name = std::move(pname);
        entry.inactive = inactive;
        entry.aax_fourcc = std::move(aax_id);
        entry.slot_handle_id = sl.handle_id;
        entry.slot_handle_gen = sl.handle_gen;
        plugins.push_back(std::move(entry));
    }
    return plugins;
}

std::vector<PluginParamInfo> EuDOFEngine::get_plugin_parameters(const TrackKey& track, uint32_t slot_index) {
    std::vector<PluginParamInfo> out;
    if (dry_run_ || slot_index > 9) return out;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return out;
    auto rh_ins = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 0u);
    if (!rh_ins.has_value()) return out;

    std::vector<wire::SubblockSlot0041> dummy_ins;
    if (!bind_subblock_params_live(rh_ins->first, rh_ins->second, 20u, dummy_ins)) return out;

    auto rh_plug = resolve_subblock_live(rh_ins->first, rh_ins->second, slot_index);
    if (!rh_plug.has_value()) return out;

    uint32_t total = std::max<uint32_t>(16u, get_subblock_param_count_live(rh_plug->first, rh_plug->second));
    std::vector<wire::SubblockSlot0041> slots;
    if (!bind_subblock_params_live(rh_plug->first, rh_plug->second, std::min<uint32_t>(total, 320u), slots, nullptr, true)) {
        return out;
    }

    std::vector<uint32_t> expected_ids;
    for (const auto& s : slots) {
        if (!s.name.empty() && s.tsil_id != 0) expected_ids.push_back(s.tsil_id);
    }
    {
        std::unique_lock<std::mutex> lk(tsil_mu_);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(550);
        tsil_cv_.wait_until(lk, std::chrono::steady_clock::now() + std::chrono::milliseconds(180));
        tsil_cv_.wait_until(lk, deadline, [&]() {
            for (uint32_t tid : expected_ids) {
                if (tsil_cache_.count(tid) == 0) return false;
            }
            return true;
        });
        for (const auto& s : slots) {
            if (s.name.empty()) continue;
            PluginParamInfo p;
            p.index = s.index;
            p.name = s.name;
            p.short_names = s.short_names;
            p.handle_id = s.handle_id;
            p.handle_gen = s.handle_gen;
            p.tsil_id = s.tsil_id;
            auto it = (s.tsil_id != 0) ? tsil_cache_.find(s.tsil_id) : tsil_cache_.end();
            if (it == tsil_cache_.end()) it = tsil_cache_.find(s.handle_id);
            if (it != tsil_cache_.end()) {
                p.has_value = true;
                p.display = it->second.display;
                p.short_display = it->second.short_display;
                p.fval = it->second.fval;
                p.raw_int = it->second.raw_int;
            } else if (!s.initial_display.empty()) {
                p.has_value = true;
                p.display = s.initial_display;
            }
            out.push_back(std::move(p));
        }
    }
    return out;
}

PluginActionResult EuDOFEngine::set_plugin_param_delta(const TrackKey& track, uint32_t slot_index,
                                                       const std::string& param_name_or_idx, int32_t delta) {
    PluginActionResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto params = get_plugin_parameters(track, slot_index);
    if (params.empty()) {
        res.status = "no_parameters";
        return res;
    }

    const PluginParamInfo* hit = nullptr;
    std::string q = to_lower_copy(trim_copy(param_name_or_idx));
    // Support numeric index (e.g. "0") or exact / unambiguous substring parameter name
    bool all_digits = !q.empty() && std::all_of(q.begin(), q.end(), [](unsigned char c) { return std::isdigit(c); });
    if (all_digits) {
        uint32_t want_idx = static_cast<uint32_t>(std::stoul(q));
        for (const auto& p : params) {
            if (p.index == want_idx) { hit = &p; break; }
        }
    }
    if (!hit) {
        for (const auto& p : params) {
            if (to_lower_copy(p.name) == q) { hit = &p; break; }
        }
    }
    if (!hit && !q.empty()) {
        std::vector<const PluginParamInfo*> matches;
        for (const auto& p : params) {
            if (to_lower_copy(p.name).find(q) != std::string::npos) matches.push_back(&p);
        }
        if (matches.size() == 1) {
            hit = matches.front();
        } else if (matches.size() > 1) {
            res.status = "ambiguous_parameter";
            return res;
        }
    }
    if (!hit) {
        res.status = "parameter_not_found";
        return res;
    }

    res.plugin_name = hit->name;
    res.before_display = hit->display;
    auto after = nudge_knob_live(hit->handle_id, hit->handle_gen, delta, hit->tsil_id);
    if (after.has_value()) {
        res.after_display = !after->display.empty() ? after->display : std::to_string(after->raw_int);
        res.ok = true;
        res.status = (res.after_display != res.before_display) ? "protocol_readback" : "unchanged";
    } else {
        res.ok = true;
        res.status = "request_sent";
    }
    return res;
}

PluginActionResult EuDOFEngine::toggle_plugin_bypass(const TrackKey& track, uint32_t slot_index) {
    PluginActionResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto plugins = list_track_plugins(track);
    const PluginSlotInfo* vp = nullptr;
    for (const auto& p : plugins) {
        if (p.slot_index == slot_index) { vp = &p; break; }
    }
    if (!vp) {
        res.status = "slot_empty";
        return res;
    }
    res.plugin_name = vp->plugin_name;

    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) {
        res.status = "slot_pool_exhausted";
        return res;
    }
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);

    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen, our_node_id_, 7u, 0u, *sl),
                        wire::IFACE_ENGINE, 0x002F);
    if (!r2f.has_value()) {
        guard.mark_unsafe();
        res.status = "bind_failed";
        return res;
    }

    int64_t t0 = platform_->monotonic_ms();
    std::string err;
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen,
                      our_node_id_, 1u, 8u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen,
                      our_node_id_, 0u, 8u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    std::optional<bool> bypassed;
    std::ostringstream cb_dbg;
    {
        std::lock_guard<std::mutex> lk(raw_cb_mu_);
        for (const auto& ev : recent_cb_events_) {
            if (ev.slot == *sl && ev.mono_ms >= t0) {
                cb_dbg << "(p=" << ev.prim << ",v=" << ev.val << ",dt=" << (ev.mono_ms - t0) << ") ";
                // prim==8 echoes our button press/release (1->0); prim==9 is Pro Tools' real insert-active LED (0=bypassed, 1=active)!
                if (ev.prim == 9) bypassed = (ev.val == 0);
            }
        }
    }
    res.detail = cb_dbg.str();
    std::string uerr;
    if (!wire_send_tcp(wire::build_unbind_control_0088(
                           pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen, our_node_id_, *sl), uerr)) {
        guard.mark_unsafe();
    }

    res.ok = true;
    res.bypassed_protocol = bypassed;
    res.status = bypassed.has_value() ? "protocol_readback" : "request_sent";
    return res;
}

PluginActionResult EuDOFEngine::set_plugin_window(const TrackKey& track, uint32_t slot_index, bool open) {
    PluginActionResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto plugins = list_track_plugins(track);
    const PluginSlotInfo* vp = nullptr;
    for (const auto& p : plugins) {
        if (p.slot_index == slot_index) { vp = &p; break; }
    }
    if (!vp) {
        res.status = "slot_empty";
        return res;
    }
    res.plugin_name = vp->plugin_name;

    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) {
        res.status = "slot_pool_exhausted";
        return res;
    }
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);

    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen, our_node_id_, 7u, 0u, *sl),
                        wire::IFACE_ENGINE, 0x002F);
    if (r2f.has_value()) {
        std::string err;
        wire_send_tcp(wire::build_surface_attr_0046(
                          pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen,
                          our_node_id_, *sl, 80u, open ? 1u : 0u), err);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::string uerr;
        if (!wire_send_tcp(wire::build_unbind_control_0088(
                               pt_node_id_, vp->slot_handle_id, vp->slot_handle_gen, our_node_id_, *sl), uerr)) {
            guard.mark_unsafe();
        }
        res.ok = true;
        res.status = "request_sent";
    } else {
        guard.mark_unsafe();
        res.status = "bind_failed";
    }
    return res;
}

PluginCatalogInfo EuDOFEngine::list_plugin_catalog(const TrackKey& track, uint32_t slot_index,
                                                   const std::string& category_filter, bool multi_mono) {
    PluginCatalogInfo info;
    if (dry_run_ || slot_index > 9) return info;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return info;
    auto rh_ins = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 0u);
    if (!rh_ins.has_value()) return info;

    std::vector<wire::SubblockSlot0041> dummy_ins;
    if (!bind_subblock_params_live(rh_ins->first, rh_ins->second, 20u, dummy_ins)) return info;

    auto rh_assign = resolve_subblock_live(rh_ins->first, rh_ins->second, 10u + slot_index, 12, 120);
    if (!rh_assign.has_value()) return info;

    std::vector<wire::SubblockSlot0041> top_items;
    if (!bind_subblock_params_live(rh_assign->first, rh_assign->second, 16u, top_items)) return info;
    for (const auto& t : top_items) {
        if (!t.name.empty()) info.top_items.push_back(t.name);
    }

    const std::string want_branch = multi_mono ? "multi-mono plugin" : "multichannel plugin";
    int branch_idx = -1;
    for (size_t i = 0; i < top_items.size(); ++i) {
        if (to_lower_copy(top_items[i].name) == want_branch) { branch_idx = static_cast<int>(i); break; }
    }
    if (branch_idx < 0) {
        for (size_t i = 0; i < top_items.size(); ++i) {
            if (to_lower_copy(top_items[i].name) == "plugin") { branch_idx = static_cast<int>(i); break; }
        }
    }
    if (branch_idx < 0) return info;
    info.branch = top_items[static_cast<size_t>(branch_idx)].name;

    auto rh_plug = resolve_subblock_live(rh_assign->first, rh_assign->second, static_cast<uint32_t>(branch_idx));
    if (!rh_plug.has_value()) return info;

    uint32_t cat_cnt = std::max<uint32_t>(48u, get_subblock_param_count_live(rh_plug->first, rh_plug->second));
    std::vector<wire::SubblockSlot0041> cats;
    if (!bind_subblock_params_live(rh_plug->first, rh_plug->second, std::min<uint32_t>(cat_cnt, 160u), cats)) return info;
    for (const auto& c : cats) {
        if (!c.name.empty()) info.categories.push_back(c.name);
    }

    if (!category_filter.empty()) {
        std::string low = to_lower_copy(category_filter);
        int ci = -1;
        for (size_t i = 0; i < cats.size(); ++i) {
            std::string cl = to_lower_copy(cats[i].name);
            if (cl == low || cl.find(low) != std::string::npos) { ci = static_cast<int>(i); break; }
        }
        if (ci >= 0) {
            auto rh_cat = resolve_subblock_live(rh_plug->first, rh_plug->second, static_cast<uint32_t>(ci));
            if (rh_cat.has_value()) {
                uint32_t pcnt = std::max<uint32_t>(32u, get_subblock_param_count_live(rh_cat->first, rh_cat->second));
                std::vector<wire::SubblockSlot0041> plugs;
                if (bind_subblock_params_live(rh_cat->first, rh_cat->second, std::min<uint32_t>(pcnt, 200u), plugs)) {
                    info.matched_category = cats[static_cast<size_t>(ci)].name;
                    for (const auto& p : plugs) {
                        if (!p.name.empty()) info.plugins.push_back(p.name);
                    }
                }
            }
        }
    }
    return info;
}

PluginActionResult EuDOFEngine::mount_plugin(const TrackKey& track, uint32_t slot_index,
                                             const std::string& plugin_name,
                                             const std::string& category_hint, bool multi_mono) {
    PluginActionResult res;
    if (slot_index > 9) {
        res.status = "invalid_slot";
        return res;
    }
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        res.plugin_name = plugin_name;
        return res;
    }

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) { res.status = "no_function_router"; return res; }
    auto rh_ins = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 0u);
    if (!rh_ins.has_value()) { res.status = "inserts_unavailable"; return res; }

    std::vector<wire::SubblockSlot0041> dummy_ins;
    if (!bind_subblock_params_live(rh_ins->first, rh_ins->second, 20u, dummy_ins)) { res.status = "bind_failed"; return res; }

    auto rh_assign = resolve_subblock_live(rh_ins->first, rh_ins->second, 10u + slot_index, 12, 120);
    if (!rh_assign.has_value()) { res.status = "assign_root_timeout"; return res; }

    std::vector<wire::SubblockSlot0041> top_items;
    if (!bind_subblock_params_live(rh_assign->first, rh_assign->second, 16u, top_items) || top_items.empty()) {
        res.status = "assign_bind_failed";
        return res;
    }

    std::string want_low = to_lower_copy(trim_copy(plugin_name));
    if (want_low == "none" || want_low == "no insert" || want_low == "empty" || want_low == "clear") {
        res.ok = confirm_assign_handle_live(track, top_items[0].handle_id, top_items[0].handle_gen);
        res.status = res.ok ? "unmounted" : "confirm_failed";
        return res;
    }

    // Check top-level favorites first
    for (const auto& x : top_items) {
        std::string xl = to_lower_copy(x.name);
        if (xl == "no insert" || xl == "plugin" || xl == "multichannel plugin" || xl == "multi-mono plugin" || xl == "i/o") {
            continue;
        }
        if (xl == want_low || (!want_low.empty() && xl.find(want_low) != std::string::npos)) {
            res.ok = confirm_assign_handle_live(track, x.handle_id, x.handle_gen);
            res.plugin_name = x.name;
            res.status = res.ok ? "mounted_favorite" : "confirm_failed";
            return res;
        }
    }

    const std::string want_branch = multi_mono ? "multi-mono plugin" : "multichannel plugin";
    int branch_idx = -1;
    for (size_t i = 0; i < top_items.size(); ++i) {
        if (to_lower_copy(top_items[i].name) == want_branch) { branch_idx = static_cast<int>(i); break; }
    }
    if (branch_idx < 0) {
        for (size_t i = 0; i < top_items.size(); ++i) {
            if (to_lower_copy(top_items[i].name) == "plugin") { branch_idx = static_cast<int>(i); break; }
        }
    }
    if (branch_idx < 0) { res.status = "plugin_branch_not_found"; return res; }

    auto rh_plug = resolve_subblock_live(rh_assign->first, rh_assign->second, static_cast<uint32_t>(branch_idx));
    if (!rh_plug.has_value()) { res.status = "category_root_failed"; return res; }

    uint32_t cat_cnt = std::max<uint32_t>(48u, get_subblock_param_count_live(rh_plug->first, rh_plug->second));
    std::vector<wire::SubblockSlot0041> cats;
    if (!bind_subblock_params_live(rh_plug->first, rh_plug->second, std::min<uint32_t>(cat_cnt, 160u), cats)) {
        res.status = "category_bind_failed";
        return res;
    }

    std::vector<size_t> order;
    auto push_unique = [&](size_t idx) {
        if (std::find(order.begin(), order.end(), idx) == order.end()) order.push_back(idx);
    };
    if (!category_hint.empty()) {
        std::string cl = to_lower_copy(category_hint);
        for (size_t i = 0; i < cats.size(); ++i) {
            std::string cn = to_lower_copy(cats[i].name);
            if (cn == cl || cn.find(cl) != std::string::npos) push_unique(i);
        }
    }
    for (size_t i = 0; i < cats.size(); ++i) {
        std::string cn = to_lower_copy(cats[i].name);
        if (!cn.empty() && want_low.find(cn) != std::string::npos) push_unique(i);
    }
    for (size_t i = 0; i < std::min<size_t>(18, cats.size()); ++i) push_unique(i);

    std::optional<std::pair<std::string, wire::SubblockSlot0041>> partial_hit;
    for (size_t ci : order) {
        auto rh_cat = resolve_subblock_live(rh_plug->first, rh_plug->second, static_cast<uint32_t>(ci));
        if (!rh_cat.has_value()) continue;
        uint32_t pcnt = std::max<uint32_t>(16u, get_subblock_param_count_live(rh_cat->first, rh_cat->second));
        std::vector<wire::SubblockSlot0041> plugs;
        if (!bind_subblock_params_live(rh_cat->first, rh_cat->second, std::min<uint32_t>(pcnt, 200u), plugs)) continue;
        for (const auto& pl : plugs) {
            std::string pl_low = to_lower_copy(pl.name);
            if (pl_low == want_low) {
                res.ok = confirm_assign_handle_live(track, pl.handle_id, pl.handle_gen);
                res.plugin_name = pl.name;
                res.detail = cats[ci].name;
                res.status = res.ok ? "mounted" : "confirm_failed";
                return res;
            }
            if (!partial_hit.has_value() && !want_low.empty() && pl_low.find(want_low) != std::string::npos) {
                partial_hit = std::make_pair(cats[ci].name, pl);
            }
        }
    }
    if (partial_hit.has_value()) {
        res.ok = confirm_assign_handle_live(track, partial_hit->second.handle_id, partial_hit->second.handle_gen);
        res.plugin_name = partial_hit->second.name;
        res.detail = partial_hit->first;
        res.status = res.ok ? "mounted_partial" : "confirm_failed";
        return res;
    }

    res.status = "plugin_not_found";
    return res;
}

std::vector<SendSlotInfo> EuDOFEngine::list_track_sends(const TrackKey& track) {
    std::vector<SendSlotInfo> sends;
    if (dry_run_) return sends;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return sends;
    auto rh_sends = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, 4u);
    if (!rh_sends.has_value()) return sends;

    std::vector<wire::SubblockSlot0041> slots;
    if (!bind_subblock_params_live(rh_sends->first, rh_sends->second, 10u, slots)) return sends;

    for (uint32_t idx = 0; idx < std::min<size_t>(10, slots.size()); ++idx) {
        const auto& sl = slots[idx];
        std::vector<std::string> cands;
        cands.push_back(sl.name);
        cands.push_back(sl.initial_display);
        for (const auto& sn : sl.short_names) cands.push_back(sn);

        std::string dest;
        for (const auto& raw_c : cands) {
            std::string cs = trim_copy(raw_c);
            if (cs.size() <= 1) continue;
            std::string low = to_lower_copy(cs);
            if (low.rfind("aux send", 0) == 0) continue;
            if (cs.size() >= 2 && cs.substr(cs.size() - 2) == "dB") continue;
            if (cs.size() >= 3 && cs[0] >= 'a' && cs[0] <= 'j' && cs[1] == ' ' && cs[2] != ' ') {
                dest = trim_copy(cs.substr(2));
            } else {
                dest = cs;
            }
            break;
        }
        if (!dest.empty()) {
            SendSlotInfo info;
            info.slot_index = idx;
            info.slot_letter = static_cast<char>('A' + idx);
            info.label = sl.name;
            info.destination = std::move(dest);
            info.level_handle_id = sl.handle_id;
            info.level_handle_gen = sl.handle_gen;
            info.tsil_id = sl.tsil_id;
            sends.push_back(std::move(info));
        }
    }
    return sends;
}

IoAssignOptions EuDOFEngine::list_io_assign_options(const TrackKey& track, const std::string& target,
                                                    uint32_t send_slot_index) {
    IoAssignOptions opts;
    if (dry_run_) return opts;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) return opts;

    uint32_t mode = 7u;
    uint32_t sub_slot = 0u;
    uint32_t first_bind = 4u;
    if (target == "input") { mode = 1u; sub_slot = 0u; first_bind = 4u; }
    else if (target == "output") { mode = 7u; sub_slot = 0u; first_bind = 4u; }
    else if (target == "send") { mode = 4u; sub_slot = 10u + send_slot_index; first_bind = 20u; }
    else return opts;

    auto rh_m = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, mode);
    if (!rh_m.has_value()) return opts;
    std::vector<wire::SubblockSlot0041> dummy;
    if (!bind_subblock_params_live(rh_m->first, rh_m->second, first_bind, dummy)) return opts;

    auto rh_a = resolve_subblock_live(rh_m->first, rh_m->second, sub_slot);
    if (!rh_a.has_value()) return opts;

    std::vector<wire::SubblockSlot0041> cats;
    std::vector<uint8_t> raw;
    if (!bind_subblock_params_live(rh_a->first, rh_a->second, 4u, cats, &raw)) return opts;

    auto lists = wire::parse_inline_choice_lists(raw);
    if (lists.size() >= 1) opts.physical = std::move(lists[0]);
    if (lists.size() >= 2) opts.buses = std::move(lists[1]);
    return opts;
}

RouteAssignResult EuDOFEngine::assign_io_or_send(const TrackKey& track, const std::string& target,
                                                 const std::string& category_kw, int32_t delta,
                                                 uint32_t send_slot_index) {
    RouteAssignResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    uint32_t mode = 4u;
    if (target == "input") mode = 1u;
    else if (target == "output") mode = 7u;
    else if (target == "send") mode = 4u;
    else { res.status = "invalid_target"; return res; }
    uint32_t sub_slot = (target == "send") ? (10u + send_slot_index) : 0u;

    auto fn_router = resolve_track_control(track, wire::P23_FUNCTION_ROUTER);
    if (!fn_router.has_value()) { res.status = "no_function_router"; return res; }

    auto rh_m = resolve_subblock_live(fn_router->handle_id, fn_router->handle_gen, mode);
    if (!rh_m.has_value()) { res.status = "routing_subblock_unavailable"; return res; }
    std::vector<wire::SubblockSlot0041> dummy;
    if (!bind_subblock_params_live(rh_m->first, rh_m->second, 20u, dummy)) { res.status = "bind_failed"; return res; }

    auto rh_a = resolve_subblock_live(rh_m->first, rh_m->second, sub_slot);
    if (!rh_a.has_value()) { res.status = "assign_subblock_unavailable"; return res; }

    std::vector<wire::SubblockSlot0041> cats;
    if (!bind_subblock_params_live(rh_a->first, rh_a->second, 8u, cats, nullptr, /*activate=*/true)) {
        res.status = "assign_bind_failed";
        return res;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    std::string kw = to_lower_copy(trim_copy(category_kw));
    const wire::SubblockSlot0041* cat = nullptr;
    for (const auto& c : cats) {
        if (!c.name.empty() && to_lower_copy(c.name).find(kw) != std::string::npos) {
            cat = &c;
            break;
        }
    }
    if (!cat) {
        res.status = "category_not_found";
        return res;
    }
    res.category = cat->name;

    // P0-3: Validate token right before mutating routing delta + confirm! NEVER blindly retry!
    auto tok = topology_.issue_token(track, cat->handle_id, cat->handle_gen, 0, /*require_exact_topology_rev=*/true);
    if (!topology_.validate_token(tok).valid) {
        res.status = "stale_token";
        return res;
    }

    std::string err;
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, cat->handle_id, cat->handle_gen,
                      our_node_id_, static_cast<uint32_t>(delta), 0u, 2u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, cat->handle_id, cat->handle_gen,
                      our_node_id_, 1u, 8u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, cat->handle_id, cat->handle_gen,
                      our_node_id_, 0u, 8u, 1u, wire_seq_.fetch_add(1)), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(350));

    if (target == "send") {
        auto sends_after = list_track_sends(track);
        for (const auto& s : sends_after) {
            if (s.slot_index == send_slot_index) {
                res.ok = true;
                res.status = "protocol_readback";
                res.after_send = s;
                return res;
            }
        }
        res.ok = !rpc_tainted_.load();
        res.status = rpc_tainted_.load() ? "unknown_after_timeout" : "request_sent";
        return res;
    }

    res.ok = !rpc_tainted_.load();
    res.status = rpc_tainted_.load() ? "unknown_after_timeout" : "request_sent";
    return res;
}

PluginActionResult EuDOFEngine::set_send_level_delta(const TrackKey& track, uint32_t send_slot_index, int32_t delta) {
    PluginActionResult res;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto sends = list_track_sends(track);
    const SendSlotInfo* hit = nullptr;
    for (const auto& s : sends) {
        if (s.slot_index == send_slot_index) { hit = &s; break; }
    }
    if (!hit) {
        res.status = "send_slot_empty";
        return res;
    }
    res.plugin_name = hit->destination;
    auto after = nudge_knob_live(hit->level_handle_id, hit->level_handle_gen, delta, hit->tsil_id);
    if (after.has_value()) {
        res.after_display = !after->display.empty() ? after->display : std::to_string(after->raw_int);
        res.ok = true;
        res.status = "protocol_readback";
    } else {
        res.ok = true;
        res.status = "request_sent";
    }
    return res;
}

std::vector<CommandInfo> EuDOFEngine::list_commands(bool force_refresh) {
    if (dry_run_) {
        return {
            {"Transport/Playback/Play", 9001, 1, 1},
            {"Transport/Playback/Stop", 9002, 1, 1},
            {"Transport/Record/Record", 9003, 1, 1},
            {"Edit/Undo", 9004, 1, 1}
        };
    }

    std::vector<std::pair<uint32_t, uint32_t>> roots;
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        if (all_cmds_loaded_ && !force_refresh) return all_cmds_;
        roots = cmd_roots_;
    }

    if (roots.empty()) {
        auto r02 = rpc_call(wire::build_root_handles_0002(), wire::IFACE_NODE, 0x0002);
        if (r02.has_value()) {
            for (const auto& [hid, gen] : wire::parse_root_handles_0002(r02->payload)) {
                auto r21 = rpc_call(wire::build_get_prop_bag_0021(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0021);
                if (!r21.has_value()) continue;
                auto bag = wire::parse_prop_bag_0021(r21->payload);
                bool is_track = !bag.prop_2c_track_type.empty() ||
                                (!bag.prop_03_guid_or_name.empty() && bag.prop_03_guid_or_name.front() == '{');
                if (!is_track) roots.emplace_back(hid, gen);
            }
        }
    }

    std::vector<CommandInfo> cmds;
    std::set<uint32_t> visited;
    std::function<void(uint32_t, uint32_t, const std::string&, int)> walk;
    walk = [&](uint32_t hid, uint32_t gen, const std::string& prefix, int depth) {
        if (depth > 5 || visited.count(hid) > 0) return;
        visited.insert(hid);
        auto r67 = rpc_call(wire::build_get_children_0067(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0067);
        if (r67.has_value()) {
            auto children = wire::parse_0067_children(r67->payload);
            if (!children.empty()) {
                for (const auto& ch : children) {
                    std::string full = prefix + "/" + ch.name;
                    if (ch.node_type == 0x0E) {
                        walk(ch.handle_id, ch.handle_gen, full, depth + 1);
                    } else {
                        cmds.push_back({full, ch.handle_id, ch.handle_gen, ch.node_type});
                    }
                }
                return;
            }
        }
        auto r2a = rpc_call(wire::build_get_leaves_002a(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x002A);
        if (r2a.has_value()) {
            for (const auto& lf : wire::parse_002a_leaves(r2a->payload)) {
                std::string full = prefix + "/" + lf.name;
                if (lf.node_type == 0x0E) {
                    walk(lf.handle_id, lf.handle_gen, full, depth + 1);
                } else {
                    cmds.push_back({full, lf.handle_id, lf.handle_gen, lf.node_type});
                }
            }
        }
    };

    for (const auto& [hid, gen] : roots) {
        auto r21 = rpc_call(wire::build_get_prop_bag_0021(pt_node_id_, hid, gen), wire::IFACE_ENGINE, 0x0021);
        if (!r21.has_value()) continue;
        auto bag = wire::parse_prop_bag_0021(r21->payload);
        std::string rname = trim_copy(bag.prop_03_guid_or_name);
        if (rname.empty()) rname = "Root";
        walk(hid, gen, rname, 0);
    }

    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        if (!roots.empty()) cmd_roots_ = roots;
        all_cmds_ = cmds;
        all_cmds_loaded_ = !cmds.empty();
    }
    return cmds;
}

PluginActionResult EuDOFEngine::execute_command(const std::string& query) {
    PluginActionResult res;
    std::string low = to_lower_copy(trim_copy(query));
    if (low.empty()) {
        res.status = "empty_query";
        return res;
    }

    auto cmds = list_commands(false);
    std::vector<const CommandInfo*> matches;
    for (const auto& c : cmds) {
        if (to_lower_copy(c.path) == low) matches.push_back(&c);
    }
    if (matches.empty()) {
        std::string suf = "/" + low;
        for (const auto& c : cmds) {
            std::string pl = to_lower_copy(c.path);
            if (pl.size() >= suf.size() && pl.compare(pl.size() - suf.size(), suf.size(), suf) == 0) {
                matches.push_back(&c);
            }
        }
    }
    if (matches.empty()) {
        for (const auto& c : cmds) {
            if (to_lower_copy(c.path).find(low) != std::string::npos) matches.push_back(&c);
        }
    }
    if (matches.empty()) {
        res.status = "command_not_found";
        return res;
    }
    if (matches.size() != 1) {
        res.status = "ambiguous_command";
        return res;
    }

    const auto* hit = matches.front();
    res.plugin_name = hit->path;
    if (dry_run_) {
        res.ok = true;
        res.status = "dry_run_ok";
        return res;
    }

    auto tok = topology_.issue_token(TrackKey{}, hit->handle_id, hit->handle_gen);
    QueuedWriteItem press;
    press.kind = QueueItemKind::GenericWrite;
    press.idempotency = WriteIdempotency::NonIdempotent;
    press.token = tok;
    press.enqueued_mono_ms = platform_->monotonic_ms();
    press.hold_after_ms = 30;
    press.wire_frame = wire::build_control_value_0046(
        pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, 1u, 0u, 1u, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(press));

    QueuedWriteItem rel = press;
    rel.hold_after_ms = 0;
    rel.wire_frame = wire::build_control_value_0046(
        pt_node_id_, hit->handle_id, hit->handle_gen, our_node_id_, 0u, 0u, 1u, wire_seq_.fetch_add(1));
    send_queue_.enqueue(std::move(rel));

    res.ok = true;
    res.status = "executed";
    return res;
}

void EuDOFEngine::on_device_disconnected(const std::string& device_id) {
    auto releases = topology_.handle_device_disconnected(device_id);
    for (const auto& dec : releases) {
        if (dec.send_wire_touch_off) {
            auto ctrl = resolve_track_control(dec.token.track, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER);
            uint32_t target_hid = ctrl ? ctrl->handle_id : dec.token.track.handle_id;
            uint32_t target_gen = ctrl ? ctrl->handle_gen : dec.token.track.handle_gen;
            QueuedWriteItem item;
            item.kind = QueueItemKind::TouchEnd;
            item.idempotency = WriteIdempotency::NonIdempotent;
            item.token = dec.token;
            item.enqueued_mono_ms = platform_->monotonic_ms();
            item.wire_frame = wire::build_control_value_0046(
                pt_node_id_, target_hid, target_gen, our_node_id_, 0, 1, 1, wire_seq_.fetch_add(1));
            send_queue_.enqueue(std::move(item));
        }
    }
}

void EuDOFEngine::tick_timeouts(int64_t non_capacitive_touch_timeout_ms) {
    auto releases = topology_.expire_non_capacitive_touches(platform_->monotonic_ms(), non_capacitive_touch_timeout_ms);
    for (const auto& dec : releases) {
        if (dec.send_wire_touch_off) {
            auto ctrl = resolve_track_control(dec.token.track, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER);
            uint32_t target_hid = ctrl ? ctrl->handle_id : dec.token.track.handle_id;
            uint32_t target_gen = ctrl ? ctrl->handle_gen : dec.token.track.handle_gen;
            QueuedWriteItem item;
            item.kind = QueueItemKind::TouchEnd;
            item.idempotency = WriteIdempotency::NonIdempotent;
            item.token = dec.token;
            item.enqueued_mono_ms = platform_->monotonic_ms();
            item.wire_frame = wire::build_control_value_0046(
                pt_node_id_, target_hid, target_gen, our_node_id_, 0, 1, 1, wire_seq_.fetch_add(1));
            send_queue_.enqueue(std::move(item));
        }
    }
}

platform::EuconPeerStatus EuDOFEngine::probe_peers_cached() const {
    if (dry_run_) return {};
    const int64_t now = platform_->monotonic_ms();
    std::lock_guard<std::mutex> lk(peer_cache_mu_);
    if (last_peer_probe_ms_ == 0 || (now - last_peer_probe_ms_) >= 1500) {
        cached_peers_ = platform_->detect_eucon_peers();
        last_peer_probe_ms_ = now;
    }
    return cached_peers_;
}

bool EuDOFEngine::should_suppress_bank_link_write() const {
    const auto mode = coexistence_mode_.load();
    if (mode == CoexistenceMode::Standalone || mode == CoexistenceMode::CoexistLinkS1) return false;
    if (mode == CoexistenceMode::CoexistPassive) return true;
    return probe_peers_cached().eucontrol_running;
}

CoexistenceStatus EuDOFEngine::coexistence_status() const {
    CoexistenceStatus st;
    st.mode = coexistence_mode_.load();
    auto peers = probe_peers_cached();
    st.protools_running = peers.protools_running;
    st.eucontrol_running = peers.eucontrol_running;
    st.mc_client_running = peers.mc_client_running;
    st.bank_link_write_suppressed = should_suppress_bank_link_write();
    st.our_node_id = our_node_id_;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        st.our_mdns_service = our_mdns_service_;
        st.daw_leftmost_track_idx = last_daw_leftmost_idx_;
        st.daw_leftmost_track_name = last_daw_leftmost_name_;
        st.daw_leftmost_raw_pid = last_daw_leftmost_pid_;
        st.daw_attention_track_idx = last_daw_attention_idx_;
        st.daw_attention_track_name = last_daw_attention_name_;
        st.daw_focus_track_idx = last_daw_focus_idx_;
        st.daw_focus_track_name = last_daw_focus_name_;
        st.recent_node_callbacks = recent_node_callbacks_;
    }
    return st;
}

void EuDOFEngine::set_coexistence_mode(CoexistenceMode mode) {
    coexistence_mode_.store(mode);
}

std::string EuDOFEngine::diagnostics_json() const {
    auto id = topology_.identity();
    auto coex = coexistence_status();
    std::ostringstream oss;
    size_t transport_cnt = 0;
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        transport_cnt = transport_cmds_.size();
    }
    oss << "{"
        << "\"host_state\":\"" << host_state_name(host_state()) << "\","
        << "\"session_name\":\"" << session_name() << "\","
        << "\"dry_run\":" << (dry_run_ ? "true" : "false") << ","
        << "\"eucon_lib_installed\":" << (platform_->is_eucon_runtime_installed() ? "true" : "false") << ","
        << "\"eucontrol_running\":" << (coex.eucontrol_running ? "true" : "false") << ","
        << "\"mc_client_running\":" << (coex.mc_client_running ? "true" : "false") << ","
        << "\"coexistence_mode\":\"" << coexistence_mode_name(coex.mode) << "\","
        << "\"bank_link_write_suppressed\":" << (coex.bank_link_write_suppressed ? "true" : "false") << ","
        << "\"our_node_id\":" << coex.our_node_id << ","
        << "\"lan_ip\":\"" << platform_->local_lan_ipv4() << "\","
        << "\"pt_port\":" << pt_port_ << ","
        << "\"pt_node_id\":" << pt_node_id_ << ","
        << "\"transport_cmds\":" << transport_cnt << ","
        << "\"conn_epoch\":" << id.conn_epoch << ","
        << "\"session_instance_id\":" << id.session_instance_id << ","
        << "\"topology_rev\":" << id.topology_rev << ","
        << "\"track_count\":" << tracks().size() << ","
        << "\"active_slots\":" << topology_.active_slot_count() << ","
        << "\"quarantined_slots\":" << topology_.quarantined_slot_count() << ","
        << "\"active_touches\":" << topology_.active_touch_count() << ","
        << "\"reserved_slots\":" << allocator_.reserved_count() << ","
        << "\"unsafe_slots\":" << allocator_.unsafe_count() << ","
        << "\"quarantined_forwarded\":" << metrics_.total_quarantined_forwarded() << ","
        << "\"udp_meter_port\":" << meter_engine_.bound_udp_port() << ","
        << "\"meter_assignments\":" << meter_engine_.assignment_count() << ","
        << "\"sent_frames\":" << send_queue_.sent_frame_count() << ","
        << "\"aborted_clean\":" << send_queue_.aborted_clean_count() << ","
        << "\"aborted_partial\":" << send_queue_.aborted_partial_count() << ","
        << "\"outcome_unknown\":" << send_queue_.outcome_unknown_count()
        << "}";
    return oss.str();
}

void EuDOFEngine::emit_feedback(const HostFeedbackEvent& ev) {
    FeedbackCb cb;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        cb = feedback_cb_;
    }
    if (cb) cb(ev);
}

bool EuDOFEngine::wire_send_tcp(const std::vector<uint8_t>& frame, std::string& err_out) {
    if (dry_run_) return true;
    std::lock_guard<std::mutex> lk(tcp_send_mu_);
    if (tcp_fd_ < 0) {
        err_out = "tcp_not_connected";
        return false;
    }
    if (!send_all_fd(tcp_fd_, frame.data(), frame.size())) {
        err_out = "tcp_send_failed";
        return false;
    }
    return true;
}

std::string EuDOFEngine::label_for_fader_index(uint16_t idx) const {
    {
        std::lock_guard<std::mutex> lk(tables_mu_);
        if (idx < vol_table_.size() && !vol_table_[idx].long_label.empty()) {
            return vol_table_[idx].long_label;
        }
    }
    return format_fader_db(static_cast<float>(idx) / 1023.0f);
}

std::string EuDOFEngine::format_fader_db(float norm) const {
    if (norm <= 0.001f) return "-inf dB";
    float db = (norm >= 0.75f) ? ((norm - 0.75f) / 0.25f) * 12.0f
                               : ((norm / 0.75f) - 1.0f) * 60.0f;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%+.1f dB", db);
    return buf;
}

}  // namespace opendof::core
