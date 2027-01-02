#include "core/engine.hpp"
#include "common/str_utils.hpp"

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

bool EuDOFEngine::start(bool async_connect) {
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
        supervisor_thread_ = std::thread(&EuDOFEngine::supervisor_loop, this);
        return false;
    }

    if (async_connect) {
        set_host_state(HostState::WaitingProTools);
        supervisor_thread_ = std::thread(&EuDOFEngine::supervisor_loop, this);
        return true;
    }

    bool ok = connect_and_attach_live();
    supervisor_thread_ = std::thread(&EuDOFEngine::supervisor_loop, this);
    return ok;
}

void EuDOFEngine::teardown_live_connection() {
    // Gracefully unassign active strip processors BEFORE dropping TCP/mDNS so Pro Tools doesn't log BrokenPipe storms!
    if (!dry_run_ && !rpc_tainted_.load() && pt_node_id_ != 0) {
        auto active = topology_.active_slots_snapshot();
        if (!active.empty()) {
            std::string off_err;
            for (const auto& sl : active) {
                (void)wire_send_tcp(wire::build_processor_attr_006f(
                                        pt_node_id_, sl.track.handle_id, sl.track.handle_gen,
                                        our_node_id_, sl.local_proc_id, 0x0B, 0, sl.local_proc_gen),
                                    off_err);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }
    conn_active_.store(false);
    cb_alive_.store(false);
    cb_ready_cv_.notify_all();
    if (mdns_reg_) {
        mdns_reg_->stop();
        mdns_reg_.reset();
    }
    if (int cfd = cb_conn_fd_.exchange(-1); cfd >= 0) { ::shutdown(cfd, SHUT_RDWR); ::close(cfd); }
    if (cb_listen_fd_ >= 0) { ::shutdown(cb_listen_fd_, SHUT_RDWR); ::close(cb_listen_fd_); cb_listen_fd_ = -1; }
    if (udp_fd_ >= 0) { ::close(udp_fd_); udp_fd_ = -1; }
    {
        std::lock_guard<std::mutex> lk(tcp_send_mu_);
        if (tcp_fd_ >= 0) { ::shutdown(tcp_fd_, SHUT_RDWR); ::close(tcp_fd_); tcp_fd_ = -1; }
    }
    if (cb_thread_.joinable()) cb_thread_.join();
    if (keepalive_thread_.joinable()) keepalive_thread_.join();
    if (udp_thread_.joinable()) udp_thread_.join();
    next_focus_poll_ms_ = 0;
    last_transport_tick_val_.store(0);
    last_transport_tick_mono_ms_.store(0);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        pending_fader_write_ms_.clear();
        last_daw_focus_pid_.clear();
        last_daw_leftmost_pid_.clear();
        last_daw_attention_pid_.clear();
        last_daw_focus_idx_ = -1;
        last_daw_focus_name_.clear();
        last_daw_leftmost_idx_ = -1;
        last_daw_leftmost_name_.clear();
        last_daw_attention_idx_ = -1;
        last_daw_attention_name_.clear();
    }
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
    if (int cfd = cb_conn_fd_.load(); cfd >= 0) { ::shutdown(cfd, SHUT_RDWR); }
    {
        std::lock_guard<std::mutex> lk(tcp_send_mu_);
        if (tcp_fd_ >= 0) { ::shutdown(tcp_fd_, SHUT_RDWR); }
    }
    if (supervisor_thread_.joinable()) supervisor_thread_.join();
    teardown_live_connection();
}

void EuDOFEngine::supervisor_loop() {
    int64_t next_reconnect_ms = 0;
    int focus_poll_fail_streak = 0;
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
            teardown_live_connection();
            topology_.handle_host_disconnected();
            focus_poll_fail_streak = 0;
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
        if (host_state() == HostState::Ready && now_ms >= next_focus_poll_ms_) {
            next_focus_poll_ms_ = now_ms + 200;
            auto match_track_by_pid = [&](const std::string& raw_pid) -> std::optional<TrackSnapshot> {
                if (raw_pid.empty()) return std::nullopt;
                std::string low_pid = common::to_lower_copy(raw_pid);
                for (const auto& t : topology_.tracks_snapshot()) {
                    if (t.key.guid.empty()) continue;
                    std::string low_g = common::to_lower_copy(t.key.guid);
                    if (low_pid.find(low_g) != std::string::npos) return t;
                }
                return std::nullopt;
            };

            // 1) 0x7F: DAW Click Focus (non-fatal single timeout; escalate only after 3 consecutive misses!)
            auto rf = rpc_call(wire::build_get_node_str_attr_0001(wire::ATTR_NODE_DAW_CLICK_FOCUS),
                               wire::IFACE_ATTR, 0x0001, 1500, false);
            if (!rf.has_value()) {
                if (++focus_poll_fail_streak >= 3) {
                    rpc_tainted_.store(true);
                }
                continue;
            }
            focus_poll_fail_streak = 0;
            if (rf.has_value()) {
                std::string raw_pid = wire::parse_utf16be_len_prefixed_reply(rf->payload);
                bool changed = false;
                if (!raw_pid.empty()) {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    if (raw_pid != last_daw_focus_pid_) {
                        last_daw_focus_pid_ = raw_pid;
                        changed = true;
                    }
                }
                if (changed) {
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
                               wire::IFACE_ATTR, 0x0001, 1500, false);
            if (rl.has_value()) {
                std::string raw_pid = wire::parse_utf16be_len_prefixed_reply(rl->payload);
                bool changed = false;
                if (!raw_pid.empty()) {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    if (raw_pid != last_daw_leftmost_pid_) {
                        last_daw_leftmost_pid_ = raw_pid;
                        changed = true;
                    }
                }
                if (changed) {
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
                               wire::IFACE_ATTR, 0x0001, 1500, false);
            if (ra.has_value()) {
                std::string raw_pid = wire::parse_utf16be_len_prefixed_reply(ra->payload);
                bool changed = false;
                if (!raw_pid.empty()) {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    if (raw_pid != last_daw_attention_pid_) {
                        last_daw_attention_pid_ = raw_pid;
                        changed = true;
                    }
                }
                if (changed) {
                    if (auto t = match_track_by_pid(raw_pid); t.has_value()) {
                        {
                            std::lock_guard<std::mutex> lk(state_mu_);
                            last_daw_attention_idx_ = static_cast<int32_t>(t->index);
                            last_daw_attention_name_ = t->name;
                        }
                        HostFeedbackEvent ev;
                        ev.kind = HostFeedbackEvent::Kind::AttentionChanged;
                        ev.track = t->key;
                        ev.track_index = t->index;
                        ev.display_text = t->name;
                        ev.event_mono_ms = now_ms;
                        emit_feedback(ev);
                    }
                }
            }

            // 4) Transport Stop detection: if 0x008C clock stops advancing for >450ms while playing, confirm via 0x002F!
            bool was_playing = false;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                was_playing = transport_state_["play"];
            }
            const int64_t last_tick_ms = last_transport_tick_mono_ms_.load();
            if (was_playing && last_tick_ms > 0 && (now_ms - last_tick_ms) > 450) {
                auto play_lamp = read_transport_lamp_live_002f("play");
                if (!play_lamp.has_value() || !*play_lamp) {
                    {
                        std::lock_guard<std::mutex> lk(state_mu_);
                        transport_state_["play"] = false;
                        transport_state_["stop"] = true;
                        transport_state_["record"] = false;
                    }
                    HostFeedbackEvent ep;
                    ep.kind = HostFeedbackEvent::Kind::TransportChanged;
                    ep.switch_name = "play";
                    ep.bool_value = false;
                    ep.event_mono_ms = now_ms;
                    emit_feedback(ep);
                    HostFeedbackEvent es;
                    es.kind = HostFeedbackEvent::Kind::TransportChanged;
                    es.switch_name = "stop";
                    es.bool_value = true;
                    es.event_mono_ms = now_ms;
                    emit_feedback(es);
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
        wire_seq_.store(1);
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

    // 6. Query session metadata & enumerate tracks (parsed cleanly inside refresh_tracks_live)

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
                                                    int timeout_ms, bool taint_on_timeout) {
    std::lock_guard<std::mutex> rlk(rpc_mu_);
    if (rpc_tainted_.load()) return std::nullopt;

    // Drain any already-readable stale/unsolicited frames on tcp_fd_ before sending this synchronous RPC
    // so late fire-and-forget replies never desync the request/reply pairing!
    uint8_t buf[65536];
    rpc_rx_queue_.clear();
    while (tcp_fd_ >= 0) {
        pollfd dpfd{tcp_fd_, POLLIN, 0};
        if (::poll(&dpfd, 1, 0) <= 0 || !(dpfd.revents & POLLIN)) break;
        ssize_t dn = ::recv(tcp_fd_, buf, sizeof(buf), 0);
        if (dn <= 0) {
            rpc_tainted_.store(true);
            return std::nullopt;
        }
        std::string ferr;
        (void)rpc_framer_.feed(buf, static_cast<size_t>(dn), ferr);
        if (!ferr.empty()) {
            rpc_tainted_.store(true);
            return std::nullopt;
        }
    }

    std::string err;
    if (!wire_send_tcp(req_frame, err)) {
        rpc_tainted_.store(true);
        return std::nullopt;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        while (!rpc_rx_queue_.empty()) {
            auto rep = std::move(rpc_rx_queue_.front());
            rpc_rx_queue_.erase(rpc_rx_queue_.begin());
            if (rep.iface == expect_iface && rep.meth == expect_meth) {
                return rep;
            }
            // Skip unrelated/async replies on the shared TCP pipe instead of tearing down the whole connection!
        }

        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            if (taint_on_timeout) rpc_tainted_.store(true);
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

    cb_conn_fd_.store(cfd);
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

    // Pause fire-and-forget write queue during track enumeration so 85+ ops/sec fader storms
    // NEVER contend with or starve 0x0015 live topology refresh RPCs!
    struct ScopedQueuePause {
        OrderedSendQueue& q;
        bool active{true};
        explicit ScopedQueuePause(OrderedSendQueue& q_) : q(q_) { q.set_paused(true); }
        void resume() {
            if (active) {
                q.set_paused(false);
                active = false;
            }
        }
        ~ScopedQueuePause() { resume(); }
    } queue_pause(send_queue_);

    // Query 0x000A session metadata FIRST so same-GUID clone switches are caught via full session path/name signature!
    std::string live_session_sig;
    if (auto r0a = rpc_call(wire::build_get_session_info_000a(), wire::IFACE_ATTR, 0x000A, 1500); r0a.has_value()) {
        auto strs = wire::extract_u16be_ascii_strings(r0a->payload, 2, 256);
        std::string sess_path;
        std::string sess_short;
        std::string sess_guid;
        for (const auto& s : strs) {
            if (s.find(".ptx") != std::string::npos || s.find('/') != std::string::npos) {
                if (sess_path.empty() || s.find(".ptx") != std::string::npos) sess_path = s;
            } else if (!s.empty() && s.front() == '{') {
                if (sess_guid.empty()) sess_guid = s;
            } else if (s.rfind("ProTools ", 0) != 0 && s.rfind("Pro Tools", 0) != 0 &&
                       s.rfind("127.0.0.1", 0) != 0 && sess_short.empty()) {
                sess_short = s;
            }
        }
        std::string display_name = sess_short;
        if (!sess_path.empty()) {
            size_t slash = sess_path.find_last_of('/');
            std::string base = (slash == std::string::npos) ? sess_path : sess_path.substr(slash + 1);
            if (base.size() > 4 && base.compare(base.size() - 4, 4, ".ptx") == 0) {
                base.resize(base.size() - 4);
            }
            if (!base.empty()) display_name = base;
        }
        if (display_name.empty()) display_name = !sess_guid.empty() ? sess_guid : (strs.empty() ? "" : strs.front());
        live_session_sig = !sess_path.empty() ? sess_path : (display_name + "|" + sess_guid);
        if (!display_name.empty()) {
            std::lock_guard<std::mutex> lk(state_mu_);
            session_name_ = display_name;
        }
    }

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

    auto diff = topology_.apply_track_enumeration(tracks, std::nullopt, live_session_sig);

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
            sync_transport_lamps_live();
        }
    }

    // Emit initial topology + READY IMMEDIATELY (~1s even on 60+ track sessions!) so hardware LCDs,
    // real-time meters, faders, and switches come alive right away instead of sitting blank for 10+ seconds!
    queue_pause.resume();
    auto updated = topology_.tracks_snapshot();
    if (!updated.empty()) {
        set_host_state(HostState::Ready);
        std::fprintf(stderr, "[eudof-core] READY: %zu tracks loaded (syncing initial fader/LED states...)\n",
                     updated.size());
        HostFeedbackEvent ev0;
        ev0.kind = HostFeedbackEvent::Kind::TracksUpdated;
        ev0.event_mono_ms = platform_->monotonic_ms();
        emit_feedback(ev0);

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
    for (size_t ti = 0; ti < updated.size() && running_.load() && conn_active_.load(); ++ti) {
        auto& t = updated[ti];
        auto rb = read_fader_live_002f(t.key);
        if (rb.ok) {
            t.fader_norm = static_cast<float>(rb.index) / 1023.0f;
            t.fader_text = rb.label;
            topology_.update_track_live_fader(t.key, t.fader_norm, t.fader_text);
        }
        if (auto solo_st = read_strip_led_live_002f(t.key, wire::PT_ROLE_SOLO); solo_st.has_value()) {
            t.solo = *solo_st;
            topology_.update_track_live_switch(t.key, "solo", t.solo);
        }
        if (auto sel_st = read_strip_led_live_002f(t.key, wire::PT_ROLE_SELECT); sel_st.has_value()) {
            t.selected = *sel_st;
            topology_.update_track_live_switch(t.key, "select", t.selected);
        }
        if (auto rec_st = read_strip_led_live_002f(t.key, wire::PT_ROLE_RECORD_LED); rec_st.has_value()) {
            t.rec_arm = *rec_st;
            topology_.update_track_live_switch(t.key, "rec", t.rec_arm);
        }
        if (auto im_st = read_strip_led_live_002f(t.key, wire::PT_ROLE_INPUT_MONITOR); im_st.has_value()) {
            t.input_monitor = *im_st;
            topology_.update_track_live_switch(t.key, "input_mon", t.input_monitor);
        }
        // Push progressive snapshot after Bank 1 (tracks 1..8) finishes so Page 1 faders/LEDs snap in immediately!
        if (ti == 7 || (ti + 1 == updated.size() && ti < 7)) {
            HostFeedbackEvent evp;
            evp.kind = HostFeedbackEvent::Kind::TracksUpdated;
            evp.event_mono_ms = platform_->monotonic_ms();
            emit_feedback(evp);
        }
    }
    if (!updated.empty()) {
        topology_.apply_track_enumeration(updated);
        set_host_state(HostState::Ready);
        std::fprintf(stderr, "[eudof-core] Full fader/LED sync complete (%zu tracks).\n", updated.size());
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
                // P1-3: Measure action_to_host_confirm_ms when Pro Tools confirms a recent fader write!
                {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    auto pit = pending_fader_write_ms_.find(*decision.track);
                    if (pit != pending_fader_write_ms_.end()) {
                        double dt = static_cast<double>(now_ms - pit->second);
                        pending_fader_write_ms_.erase(pit);
                        if (dt >= 0.0 && dt <= 1500.0) {
                            auto id = topology_.identity();
                            metrics_.record_latency({"action_to_host_confirm_ms", LatencyPhase::Steady, dt,
                                                     id.conn_epoch, id.session_instance_id, id.topology_rev});
                        }
                    }
                }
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
            else if (decision.slot_kind == StripSlotKind::InputMonitor) sw = "input_mon";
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

    // 4b. Real-time Track Color Change pushback (ENGINE : 0x007D, 116B)
    if (frame.iface == wire::IFACE_ENGINE && frame.meth == 0x007D) {
        if (auto ce = wire::parse_color_007d(frame.payload); ce.has_value() && ce->track_hid != 0) {
            std::string hex = wire::argb_to_hex_color(ce->argb);
            if (auto tk = topology_.update_track_live_color(ce->track_hid, hex); tk.has_value()) {
                HostFeedbackEvent ev;
                ev.kind = HostFeedbackEvent::Kind::TrackColorChanged;
                ev.track = *tk;
                ev.display_text = hex;
                ev.event_mono_ms = platform_->monotonic_ms();
                emit_feedback(ev);
            }
        }
        return;
    }

    // 4c. Transport Clock Tick pushback (ENGINE : 0x008C, 8B) -> real-time Play LED detection!
    if (frame.iface == wire::IFACE_ENGINE && frame.meth == 0x008C && frame.payload.size() >= 8) {
        uint64_t tick = (static_cast<uint64_t>(wire::read_u32_be(frame.payload.data())) << 32) |
                        static_cast<uint64_t>(wire::read_u32_be(frame.payload.data() + 4));
        uint64_t prev = last_transport_tick_val_.exchange(tick);
        if (prev != 0 && tick != prev) {
            const int64_t now_ms = platform_->monotonic_ms();
            last_transport_tick_mono_ms_.store(now_ms);
            bool transitioned_to_play = false;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                if (!transport_state_["play"]) {
                    transport_state_["play"] = true;
                    transport_state_["stop"] = false;
                    transitioned_to_play = true;
                }
            }
            if (transitioned_to_play) {
                HostFeedbackEvent ep;
                ep.kind = HostFeedbackEvent::Kind::TransportChanged;
                ep.switch_name = "play";
                ep.bool_value = true;
                ep.event_mono_ms = now_ms;
                emit_feedback(ep);
                HostFeedbackEvent es;
                es.kind = HostFeedbackEvent::Kind::TransportChanged;
                es.switch_name = "stop";
                es.bool_value = false;
                es.event_mono_ms = now_ms;
                emit_feedback(es);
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
            // Bind Fader/Mute (6), Solo (9), Select (10), Record LED (12), Input Monitor (7) on the SAME local_proc_id!
            const std::pair<uint32_t, uint32_t> strip_fns[5] = {
                {wire::P23_VOLUME_FADER, slot->fader_local_slot},
                {wire::P23_SOLO, slot->solo_local_slot},
                {wire::P23_SELECT, slot->select_local_slot},
                {12u, slot->rec_local_slot},
                {wire::P23_INPUT_MONITOR, slot->input_mon_local_slot}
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
    if (auto im_st = read_strip_led_live_002f(track, wire::PT_ROLE_INPUT_MONITOR); im_st.has_value()) {
        topology_.update_track_live_switch(track, "input_mon", *im_st);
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

std::optional<bool> EuDOFEngine::read_transport_lamp_live_002f(const std::string& cmd) {
    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        auto it = transport_state_.find(cmd);
        return (it != transport_state_.end()) ? std::optional<bool>(it->second) : std::nullopt;
    }
    ControlHandle h;
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        auto it = transport_cmds_.find(cmd);
        if (it == transport_cmds_.end()) return std::nullopt;
        h = it->second;
    }
    auto sl = allocator_.allocate(2, SlotPoolKind::EphemeralTemp);
    if (!sl.has_value()) return std::nullopt;
    ScopedTempSlot guard(allocator_, *sl, 2);
    topology_.register_known_aux_range(*sl, 2);
    auto r2f = rpc_call(wire::build_bind_control_002f(
                            pt_node_id_, h.handle_id, h.handle_gen, our_node_id_, h.node_type, 0u, *sl),
                        wire::IFACE_ENGINE, 0x002F, 1500);
    std::string uerr;
    if (!wire_send_tcp(wire::build_unbind_control_0088(
                           pt_node_id_, h.handle_id, h.handle_gen, our_node_id_, *sl), uerr)) {
        guard.mark_unsafe();
    }
    if (!r2f.has_value()) return std::nullopt;
    return wire::decode_transport_lamp_002f_reply(r2f->payload, h.handle_id);
}

void EuDOFEngine::sync_transport_lamps_live() {
    if (dry_run_) return;
    const int64_t now_ms = platform_->monotonic_ms();
    for (const char* cmd : {"play", "stop", "record"}) {
        if (auto v = read_transport_lamp_live_002f(cmd); v.has_value()) {
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                transport_state_[cmd] = *v;
            }
            HostFeedbackEvent ev;
            ev.kind = HostFeedbackEvent::Kind::TransportChanged;
            ev.switch_name = cmd;
            ev.bool_value = *v;
            ev.event_mono_ms = now_ms;
            emit_feedback(ev);
        }
    }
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
                          pt_node_id_, blk_hid, blk_gen, our_node_id_, *base_opt, subblock_seq_.fetch_add(1)), aerr);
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
                      pt_node_id_, param_hid, param_gen, our_node_id_, 1u, 1u, 1u, 0u), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    {
        std::lock_guard<std::mutex> lk(tsil_mu_);
        tsil_cache_.erase(key);
    }
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, param_hid, param_gen, our_node_id_,
                      static_cast<uint32_t>(delta), 0u, 2u, 0u), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    wire_send_tcp(wire::build_control_value_0046(
                      pt_node_id_, param_hid, param_gen, our_node_id_, 0u, 1u, 1u, 0u), err);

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
                                 pt_node_id_, hid, gen, our_node_id_, 1u, 2u, 1u, 0u), err);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    bool ok2 = wire_send_tcp(wire::build_control_value_0046(
                                 pt_node_id_, hid, gen, our_node_id_, 0u, 2u, 1u, 0u), err);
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
        pt_node_id_, target_hid, target_gen, our_node_id_, 1, 1, 1, 0u);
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
        pt_node_id_, target_hid, target_gen, our_node_id_, idx, 0, 1, 0u);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        pending_fader_write_ms_[track] = item.enqueued_mono_ms;
    }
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
        pt_node_id_, target_hid, target_gen, our_node_id_, 0, 1, 1, 0u);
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
            pt_node_id_, h.handle_id, h.handle_gen, our_node_id_, val, et, 1, 0u);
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

    // Surround / Atmos 2D/3D Panner: touch Front + Front/Rear mode-5 axes, write p23=56 (pt_cy*101 + cx), and optional Height (z)!
    // Note: Pro Tools p23=56 uses 0=Front, 100=Rear (inverted from logical y where +1=Front, -1=Rear).
    auto p2d = resolve_track_control(track, 56u);
    auto axes = resolve_pan_axes_live(track);
    if (p2d.has_value()) {
        uint32_t cx = static_cast<uint32_t>(std::lround(std::clamp((x + 1.0f) * 0.5f, 0.0f, 1.0f) * 100.0f));
        uint32_t cy = static_cast<uint32_t>(std::lround(std::clamp((y + 1.0f) * 0.5f, 0.0f, 1.0f) * 100.0f));
        uint32_t pt_cy = 100u - cy;
        uint32_t enc = pt_cy * 101u + cx;
        auto push_frame = [&](uint32_t hid, uint32_t gen, uint32_t val, uint32_t et, QueueItemKind k) {
            QueuedWriteItem it;
            it.gesture_id = gesture_id;
            it.kind = k;
            it.idempotency = (k == QueueItemKind::ContinuousValue) ? WriteIdempotency::IdempotentCoalescable
                                                                   : WriteIdempotency::NonIdempotent;
            it.token = tok;
            it.token.target_hid = hid;
            it.token.target_gen = gen;
            it.enqueued_mono_ms = platform_->monotonic_ms();
            it.wire_frame = wire::build_control_value_0046(pt_node_id_, hid, gen, our_node_id_, val, et, 1, 0u);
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
            it.idempotency = (k == QueueItemKind::ContinuousValue) ? WriteIdempotency::IdempotentCoalescable
                                                                   : WriteIdempotency::NonIdempotent;
            it.token = tok;
            it.token.target_hid = axes.height_z->handle_id;
            it.token.target_gen = axes.height_z->handle_gen;
            it.enqueued_mono_ms = platform_->monotonic_ms();
            it.wire_frame = wire::build_control_value_0046(
                pt_node_id_, axes.height_z->handle_id, axes.height_z->handle_gen, our_node_id_, val, et, 1, 0u);
            send_queue_.enqueue(std::move(it));
        };
        push_z(1, 1, QueueItemKind::TouchBegin);
        push_z(cz, 0, QueueItemKind::ContinuousValue);
        push_z(0, 1, QueueItemKind::TouchEnd);
    }
    return true;
}

bool EuDOFEngine::set_track_switch(const std::string&, const TrackKey& track,
                                   const std::string& sw_name, bool on, bool is_toggle) {
    // When caller requests an explicit SetValue (not Toggle), check live known state so we never
    // accidentally invert a switch that is ALREADY in the desired state with a blind 1->0 pulse!
    if (!is_toggle && sw_name != "select") {
        std::optional<bool> cur;
        if (dry_run_) {
            std::lock_guard<std::mutex> lk(state_mu_);
            for (const auto& t : dry_tracks_) {
                if (t.key == track) {
                    if (sw_name == "mute") cur = t.mute;
                    else if (sw_name == "solo") cur = t.solo;
                    else if (sw_name == "rec") cur = t.rec_arm;
                    else if (sw_name == "input_mon") cur = t.input_monitor;
                    break;
                }
            }
        } else if (auto t = topology_.find_track_by_key(track); t.has_value()) {
            if (sw_name == "mute") cur = t->mute;
            else if (sw_name == "solo") cur = t->solo;
            else if (sw_name == "rec") cur = t->rec_arm;
            else if (sw_name == "input_mon") cur = t->input_monitor;
        }
        if (cur.has_value() && *cur == on) {
            return true;
        }
    }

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
    } else if (sw_name == "input_mon") {
        ctrl = resolve_track_control(track, wire::P23_INPUT_MONITOR, wire::PT_ROLE_INPUT_MONITOR);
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
        pt_node_id_, target_hid, target_gen, our_node_id_, 1u, event_type, 1, 0u);
    send_queue_.enqueue(std::move(press));

    QueuedWriteItem rel;
    rel.kind = QueueItemKind::GenericWrite;
    rel.idempotency = WriteIdempotency::NonIdempotent;
    rel.token = tok;
    rel.enqueued_mono_ms = platform_->monotonic_ms();
    rel.wire_frame = wire::build_control_value_0046(
        pt_node_id_, target_hid, target_gen, our_node_id_, 0u, event_type, 1, 0u);
    send_queue_.enqueue(std::move(rel));

    if (dry_run_) {
        bool new_val = on;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            for (auto& t : dry_tracks_) {
                if (t.key == track) {
                    if (sw_name == "mute") { new_val = is_toggle ? !t.mute : on; t.mute = new_val; }
                    else if (sw_name == "solo") { new_val = is_toggle ? !t.solo : on; t.solo = new_val; }
                    else if (sw_name == "select") { new_val = is_toggle ? !t.selected : on; t.selected = new_val; }
                    else if (sw_name == "rec") { new_val = is_toggle ? !t.rec_arm : on; t.rec_arm = new_val; }
                    else if (sw_name == "input_mon") { new_val = is_toggle ? !t.input_monitor : on; t.input_monitor = new_val; }
                    break;
                }
            }
        }
        HostFeedbackEvent ev;
        ev.kind = HostFeedbackEvent::Kind::SwitchChanged;
        ev.track = track;
        ev.switch_name = sw_name;
        ev.bool_value = new_val;
        ev.event_mono_ms = platform_->monotonic_ms();
        emit_feedback(ev);
    }
    return true;
}

bool EuDOFEngine::set_attention_track(const TrackKey& track) {
    auto t = dry_run_ ? std::optional<TrackSnapshot>{} : topology_.find_track_by_key(track);
    if (dry_run_) {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (const auto& dt : dry_tracks_) {
            if (dt.key == track) { t = dt; break; }
        }
    }
    if (!t.has_value()) return false;
    std::string pid = t->persistence_id;
    if (!dry_run_) {
        if (pid.empty()) {
            auto r18 = rpc_call(wire::build_get_proc_str_attr_0018(pt_node_id_, track.handle_id, track.handle_gen, wire::ATTR_PROC_PID),
                                wire::IFACE_ENGINE, 0x0018, 1500);
            if (r18.has_value()) pid = wire::parse_utf16be_len_prefixed_reply(r18->payload);
        }
        if (pid.empty()) return false;
        std::string err;
        if (!wire_send_tcp(wire::build_node_str_attr_0013(wire::ATTR_NODE_ATTENTION_TRACK, pid), err)) {
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        last_daw_attention_pid_ = pid;
        last_daw_attention_idx_ = static_cast<int32_t>(t->index);
        last_daw_attention_name_ = t->name;
    }
    HostFeedbackEvent ev;
    ev.kind = HostFeedbackEvent::Kind::AttentionChanged;
    ev.track = t->key;
    ev.track_index = t->index;
    ev.display_text = t->name;
    ev.event_mono_ms = platform_->monotonic_ms();
    emit_feedback(ev);
    return true;
}

bool EuDOFEngine::clear_attention_track() {
    if (!dry_run_) {
        std::string err;
        if (!wire_send_tcp(wire::build_node_str_attr_0013(wire::ATTR_NODE_ATTENTION_TRACK, ""), err)) {
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        last_daw_attention_pid_.clear();
        last_daw_attention_idx_ = -1;
        last_daw_attention_name_.clear();
    }
    HostFeedbackEvent ev;
    ev.kind = HostFeedbackEvent::Kind::AttentionChanged;
    ev.track_index = UINT32_MAX;
    ev.event_mono_ms = platform_->monotonic_ms();
    emit_feedback(ev);
    return true;
}

void EuDOFEngine::record_device_rx_latency_ms(double ms) {
    if (ms < 0.0 || ms > 5000.0) return;
    auto id = topology_.identity();
    metrics_.record_latency({"host_auto_to_device_rx_ms", LatencyPhase::Steady, ms,
                             id.conn_epoch, id.session_instance_id, id.topology_rev});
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
        pt_node_id_, h.handle_id, h.handle_gen, our_node_id_, 1u, 0, 1, 0u);
    send_queue_.enqueue(std::move(press));

    QueuedWriteItem rel = press;
    rel.hold_after_ms = 0;
    rel.wire_frame = wire::build_control_value_0046(
        pt_node_id_, h.handle_id, h.handle_gen, our_node_id_, 0u, 0, 1, 0u);
    send_queue_.enqueue(std::move(rel));
    return true;
}

void EuDOFEngine::enqueue_touch_releases(const std::vector<TouchReleaseDecision>& releases) {
    for (const auto& dec : releases) {
        if (!dec.send_wire_touch_off) continue;
        auto ctrl = resolve_track_control(dec.token.track, wire::P23_VOLUME_FADER, wire::PT_ROLE_FADER);
        uint32_t target_hid = ctrl ? ctrl->handle_id : dec.token.track.handle_id;
        uint32_t target_gen = ctrl ? ctrl->handle_gen : dec.token.track.handle_gen;
        QueuedWriteItem item;
        item.kind = QueueItemKind::TouchEnd;
        item.idempotency = WriteIdempotency::NonIdempotent;
        item.token = dec.token;
        item.token.target_hid = target_hid;
        item.token.target_gen = target_gen;
        item.enqueued_mono_ms = platform_->monotonic_ms();
        item.wire_frame = wire::build_control_value_0046(
            pt_node_id_, target_hid, target_gen, our_node_id_, 0, 1, 1, 0u);
        send_queue_.enqueue(std::move(item));
    }
}

void EuDOFEngine::on_device_disconnected(const std::string& device_id) {
    enqueue_touch_releases(topology_.handle_device_disconnected(device_id));
}

void EuDOFEngine::tick_timeouts(int64_t non_capacitive_touch_timeout_ms) {
    enqueue_touch_releases(
        topology_.expire_non_capacitive_touches(platform_->monotonic_ms(), non_capacitive_touch_timeout_ms));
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
        << "\"session_name\":\"" << common::json_escape(session_name()) << "\","
        << "\"dry_run\":" << (dry_run_ ? "true" : "false") << ","
        << "\"eucon_lib_installed\":" << (platform_->is_eucon_runtime_installed() ? "true" : "false") << ","
        << "\"eucontrol_running\":" << (coex.eucontrol_running ? "true" : "false") << ","
        << "\"mc_client_running\":" << (coex.mc_client_running ? "true" : "false") << ","
        << "\"coexistence_mode\":\"" << coexistence_mode_name(coex.mode) << "\","
        << "\"bank_link_write_suppressed\":" << (coex.bank_link_write_suppressed ? "true" : "false") << ","
        << "\"our_node_id\":" << coex.our_node_id << ","
        << "\"lan_ip\":\"" << common::json_escape(platform_->local_lan_ipv4()) << "\","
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
        << "\"outcome_unknown\":" << send_queue_.outcome_unknown_count() << ","
        << "\"metrics\":" << metrics_.to_json_summary()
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
    // Stamp strictly monotonic 0x0046 sequence number RIGHT HERE under tcp_send_mu_ so queue coalescing
    // and multi-threaded callers can NEVER produce sequence number gaps or out-of-order frames!
    if (wire::is_control_value_0046_frame(frame.data(), frame.size())) {
        uint8_t stamped[136];
        std::memcpy(stamped, frame.data(), 136);
        wire::patch_control_value_0046_seq(stamped, 136, wire_seq_.fetch_add(1));
        if (!send_all_fd(tcp_fd_, stamped, 136)) {
            err_out = "tcp_send_failed";
            return false;
        }
        return true;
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
