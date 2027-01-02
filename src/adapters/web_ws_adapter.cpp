#include "adapters/web_ws_adapter.hpp"
#include "common/str_utils.hpp"

#include <arpa/inet.h>
#include <array>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

namespace opendof::adapters {
namespace {

// Compact self-contained SHA-1 for RFC 6455 WebSocket handshake (zero OpenSSL dependency).
std::array<uint8_t, 20> sha1_bytes(const std::string& input) {
    uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE, h3 = 0x10325476, h4 = 0xC3D2E1F0;
    std::vector<uint8_t> msg(input.begin(), input.end());
    uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8;
    msg.push_back(0x80);
    while ((msg.size() % 64) != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFF));

    auto rol = [](uint32_t v, int bits) { return (v << bits) | (v >> (32 - bits)); };
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4]) << 24) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(msg[off + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t tmp = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    std::array<uint8_t, 20> out{};
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4] = static_cast<uint8_t>((hs[i] >> 24) & 0xFF);
        out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFF);
        out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFF);
        out[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFF);
    }
    return out;
}

std::string base64_encode(const uint8_t* data, size_t len) {
    static const char* kTbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

bool send_all(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::send(fd, p + off, len - off, 0);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool recv_exact_fd(int fd, uint8_t* dst, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::recv(fd, dst + off, len - off, 0);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

// Case-insensitive HTTP header extraction from raw header block.
std::optional<std::string> find_http_header(const std::string& header_block, const std::string& name_lower) {
    size_t pos = 0;
    while (pos < header_block.size()) {
        size_t eol = header_block.find("\r\n", pos);
        std::string line = (eol == std::string::npos) ? header_block.substr(pos) : header_block.substr(pos, eol - pos);
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            if (common::to_lower_copy(common::trim_copy(line.substr(0, colon))) == name_lower) {
                return common::trim_copy(line.substr(colon + 1));
            }
        }
        if (eol == std::string::npos) break;
        pos = eol + 2;
    }
    return std::nullopt;
}

std::string url_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            o.push_back(' ');
        } else if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                o.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            o.push_back(s[i]);
        } else {
            o.push_back(s[i]);
        }
    }
    return o;
}

std::map<std::string, std::string> parse_query(const std::string& qs) {
    std::map<std::string, std::string> m;
    size_t pos = 0;
    while (pos < qs.size()) {
        size_t amp = qs.find('&', pos);
        std::string part = (amp == std::string::npos) ? qs.substr(pos) : qs.substr(pos, amp - pos);
        size_t eq = part.find('=');
        if (eq != std::string::npos) {
            m[url_decode(part.substr(0, eq))] = url_decode(part.substr(eq + 1));
        } else if (!part.empty()) {
            m[url_decode(part)] = "";
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return m;
}

}  // namespace

void WebWsAdapter::WsClientSession::close_socket() {
    std::lock_guard<std::mutex> lk(send_mu);
    int f = fd.exchange(-1);
    if (f >= 0) {
        ::shutdown(f, SHUT_RDWR);
        ::close(f);
    }
}

WebWsAdapter::WebWsAdapter(bridge::SurfaceBridge& bridge,
                           core::ICoreEngine& engine,
                           uint16_t http_port,
                           std::filesystem::path web_dir,
                           profiles::ProfileRegistry* profiles,
                           MidiMcuAdapter* midi_mcu)
    : bridge_(bridge),
      engine_(engine),
      profiles_(profiles),
      midi_mcu_(midi_mcu),
      http_port_(http_port),
      web_dir_(std::move(web_dir)) {}

WebWsAdapter::~WebWsAdapter() {
    stop();
}

bool WebWsAdapter::start() {
    if (running_.exchange(true)) return true;
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        running_.store(false);
        return false;
    }
    int one = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    timeval tv{0, 150000};
    setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(http_port_);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 16) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        running_.store(false);
        return false;
    }
    socklen_t alen = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
        bound_port_ = ntohs(addr.sin_port);
    }
    accept_thread_ = std::thread(&WebWsAdapter::accept_loop, this);
    return true;
}

void WebWsAdapter::reap_finished_threads_locked() {
    for (auto it = workers_.begin(); it != workers_.end(); ) {
        if (it->done && it->done->load()) {
            if (it->th.joinable()) it->th.join();
            it = workers_.erase(it);
        } else {
            ++it;
        }
    }
}

void WebWsAdapter::stop() {
    if (!running_.exchange(false)) return;
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    // Proactively shut down all active WebSocket and HTTP client sockets so worker threads unblock immediately!
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        for (const auto& s : ws_clients_) {
            int f = s->fd.load();
            if (f >= 0) ::shutdown(f, SHUT_RDWR);
        }
        for (int f : active_http_fds_) {
            if (f >= 0) ::shutdown(f, SHUT_RDWR);
        }
    }
    std::vector<WorkerSlot> to_join;
    {
        std::lock_guard<std::mutex> lk(workers_mu_);
        to_join.swap(workers_);
    }
    for (auto& w : to_join) {
        if (w.th.joinable()) w.th.join();
    }
}

void WebWsAdapter::accept_loop() {
    while (running_.load()) {
        pollfd pfd{listen_fd_, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLNVAL | POLLERR | POLLHUP)) break;
        sockaddr_in cli{};
        socklen_t clen = sizeof(cli);
        int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &clen);
        if (fd < 0) continue;

        auto done_flag = std::make_shared<std::atomic<bool>>(false);
        std::lock_guard<std::mutex> lk(workers_mu_);
        reap_finished_threads_locked();
        WorkerSlot slot;
        slot.done = done_flag;
        slot.th = std::thread([this, fd, done_flag]() {
            handle_client(fd);
            done_flag->store(true);
        });
        workers_.push_back(std::move(slot));
    }
}

bool WebWsAdapter::send_ws_text(const std::shared_ptr<WsClientSession>& sess, const std::string& text) {
    if (!sess) return false;
    std::lock_guard<std::mutex> lk(sess->send_mu);
    int fd = sess->fd.load();
    if (fd < 0) return false;
    std::vector<uint8_t> frame;
    frame.push_back(0x81);  // FIN + text
    if (text.size() < 126) {
        frame.push_back(static_cast<uint8_t>(text.size()));
    } else if (text.size() <= 65535) {
        frame.push_back(126);
        frame.push_back(static_cast<uint8_t>((text.size() >> 8) & 0xFF));
        frame.push_back(static_cast<uint8_t>(text.size() & 0xFF));
    } else {
        return false;
    }
    frame.insert(frame.end(), text.begin(), text.end());
    return send_all(fd, frame.data(), frame.size());
}

void WebWsAdapter::broadcast_ws_event(const OscMessage& msg) {
    std::vector<std::shared_ptr<WsClientSession>> targets;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        targets.assign(ws_clients_.begin(), ws_clients_.end());
    }
    if (targets.empty()) return;
    std::string payload = osc_to_json(msg);
    for (const auto& s : targets) {
        send_ws_text(s, payload);
    }
}

void WebWsAdapter::broadcast_control_event(const OscMessage& msg) {
    std::vector<std::shared_ptr<WsClientSession>> targets;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        targets.assign(ws_control_clients_.begin(), ws_control_clients_.end());
    }
    if (targets.empty()) return;
    std::string payload = osc_to_json(msg);
    for (const auto& s : targets) {
        send_ws_text(s, payload);
    }
}

void WebWsAdapter::handle_websocket_session(int fd, const std::string& header_block, const std::string& target_url) {
    auto key_opt = find_http_header(header_block, "sec-websocket-key");
    if (!key_opt.has_value() || key_opt->empty()) {
        ::close(fd);
        return;
    }
    auto digest = sha1_bytes(*key_opt + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    std::string accept_val = base64_encode(digest.data(), digest.size());
    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept_val + "\r\n\r\n";
    if (!send_all(fd, resp.data(), resp.size())) {
        ::close(fd);
        return;
    }

    // Parse query parameters (`?role=control` or `?id=mixer-1`)
    std::string ws_role = "surface";
    std::string ws_custom_id;
    if (auto qp = target_url.find('?'); qp != std::string::npos) {
        auto qm = parse_query(target_url.substr(qp + 1));
        if (qm.count("role")) ws_role = qm["role"];
        if (qm.count("id")) {
            for (char c : qm["id"]) {
                if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == ':') {
                    ws_custom_id.push_back(c);
                }
            }
            if (ws_custom_id.size() > 32) ws_custom_id.resize(32);
        }
    }

    const bool is_control_only = (ws_role == "control");
    auto sess = std::make_shared<WsClientSession>();
    sess->fd.store(fd);
    sess->is_control_only = is_control_only;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        ws_clients_.insert(sess);
        if (is_control_only) ws_control_clients_.insert(sess);
    }

    const std::string dev_id = is_control_only
        ? ("ctrl:" + std::to_string(next_client_id_.fetch_add(1)))
        : (!ws_custom_id.empty()
               ? (ws_custom_id.rfind("web:", 0) == 0 ? ws_custom_id : ("web:" + ws_custom_id))
               : ("web:mixer-" + std::to_string(next_client_id_.fetch_add(1))));
    if (!is_control_only) {
        bridge::DeviceViewConfig cfg;
        cfg.device_id = dev_id;
        cfg.transport = "web_ws";
        cfg.profile_id = "default_osc";
        cfg.bank_size = 8;
        std::weak_ptr<WsClientSession> weak_sess = sess;
        bridge_.register_device(cfg, [this, weak_sess, dev_id](const bridge::BridgeAction& act) {
            auto s = weak_sess.lock();
            if (!s || s->fd.load() < 0) return;
            std::vector<OscMessage> msgs = profiles_
                ? profiles_->translate_outbound(bridge_.get_device_profile(dev_id), act)
                : bridge_action_to_osc(act);
            for (const auto& om : msgs) {
                send_ws_text(s, osc_to_json(om));
            }
        });
    } else {
        // Control/menu-bar/panner client: receive host state immediately without taking a mixer strip slot!
        send_ws_text(sess, osc_to_json({"/bridge/state", {core::host_state_name(engine_.host_state())}}));
    }

    while (running_.load()) {
        uint8_t hdr[2];
        if (!recv_exact_fd(fd, hdr, 2)) break;
        uint8_t opcode = hdr[0] & 0x0F;
        bool masked = (hdr[1] & 0x80) != 0;
        uint64_t plen = hdr[1] & 0x7F;
        if (plen == 126) {
            uint8_t ext[2];
            if (!recv_exact_fd(fd, ext, 2)) break;
            plen = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
        } else if (plen == 127 || plen > 65535) {
            break;
        }
        uint8_t mask[4] = {};
        if (masked && !recv_exact_fd(fd, mask, 4)) break;
        std::string payload(static_cast<size_t>(plen), '\0');
        if (plen > 0 && !recv_exact_fd(fd, reinterpret_cast<uint8_t*>(payload.data()), static_cast<size_t>(plen))) {
            break;
        }
        if (masked) {
            for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= mask[i % 4];
        }
        if (opcode == 0x8) break;  // Close
        if (opcode == 0x1) {       // Text
            if (auto om = json_to_osc(payload); om.has_value()) {
                if (om->address.rfind("/panner/", 0) == 0 && !om->args.empty()) {
                    auto as_int = [](const OscArg& a) -> int32_t {
                        if (std::holds_alternative<int32_t>(a)) return std::get<int32_t>(a);
                        if (std::holds_alternative<float>(a)) return static_cast<int32_t>(std::get<float>(a));
                        if (std::holds_alternative<std::string>(a)) {
                            try { return static_cast<int32_t>(std::stoi(std::get<std::string>(a))); } catch (...) {}
                        }
                        return 0;
                    };
                    auto as_str = [](const OscArg& a) -> std::string {
                        if (std::holds_alternative<std::string>(a)) return std::get<std::string>(a);
                        if (std::holds_alternative<int32_t>(a)) return std::to_string(std::get<int32_t>(a));
                        return "";
                    };
                    int32_t tidx = as_int(om->args[0]);
                    auto trks = engine_.tracks();
                    if (tidx >= 0 && static_cast<size_t>(tidx) < trks.size()) {
                        const auto& tk = trks[static_cast<size_t>(tidx)].key;
                        if (om->address == "/panner/xy/touch" && om->args.size() >= 2) {
                            std::string ch = (om->args.size() >= 3) ? as_str(om->args[2]) : "auto";
                            engine_.set_pan_2d_touch(tk, as_int(om->args[1]) != 0, ch);
                        } else if (om->address == "/panner/xy" && om->args.size() >= 3) {
                            std::string ch = (om->args.size() >= 4) ? as_str(om->args[3]) : "auto";
                            engine_.set_pan_2d_xy(tk, as_int(om->args[1]), as_int(om->args[2]), false, ch);
                        } else if (om->address == "/panner/param/touch" && om->args.size() >= 3) {
                            engine_.set_pan_param_touch(tk, as_str(om->args[1]), as_int(om->args[2]) != 0);
                        } else if (om->address == "/panner/param/set" && om->args.size() >= 3) {
                            auto r = engine_.set_pan_param_value(
                                tk, as_str(om->args[1]), static_cast<uint32_t>(std::max(0, as_int(om->args[2]))), false, false);
                            if (!r.ok && r.status == "blocked_by_size") {
                                send_ws_text(sess, osc_to_json({"/panner/error", {r.status, r.detail}}));
                            }
                        } else if (om->address == "/panner/param/oneshot" && om->args.size() >= 3) {
                            bool allow_sz = (om->args.size() >= 4 && as_int(om->args[3]) != 0);
                            auto r = engine_.set_pan_param_value(
                                tk, as_str(om->args[1]), static_cast<uint32_t>(std::max(0, as_int(om->args[2]))), true, allow_sz);
                            if (!r.ok && r.status == "blocked_by_size") {
                                send_ws_text(sess, osc_to_json({"/panner/error", {r.status, r.detail}}));
                            }
                        }
                    }
                } else {
                    auto act = profiles_
                        ? profiles_->translate_inbound(bridge_.get_device_profile(dev_id), *om, dev_id)
                        : osc_to_bridge_action(*om, dev_id);
                    if (act.has_value()) {
                        bridge_.handle_device_action(*act);
                    }
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        ws_clients_.erase(sess);
        ws_control_clients_.erase(sess);
    }
    if (!is_control_only) {
        bridge_.unregister_device(dev_id);
    }
    sess->close_socket();
}

void WebWsAdapter::handle_client(int fd) {
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        active_http_fds_.insert(fd);
    }
    struct HttpFdGuard {
        WebWsAdapter* self;
        int fd;
        bool active{true};
        ~HttpFdGuard() {
            if (!active) return;
            std::lock_guard<std::mutex> lk(self->clients_mu_);
            self->active_http_fds_.erase(fd);
        }
    } guard{this, fd};

    char req_buf[4096];
    ssize_t n = ::recv(fd, req_buf, sizeof(req_buf) - 1, 0);
    if (n <= 0) {
        ::close(fd);
        return;
    }
    req_buf[n] = '\0';
    std::string req(req_buf, static_cast<size_t>(n));

    std::string method;
    std::string target_url;
    size_t sp1 = req.find(' ');
    if (sp1 != std::string::npos) {
        method = req.substr(0, sp1);
        size_t sp2 = req.find(' ', sp1 + 1);
        if (sp2 != std::string::npos) target_url = req.substr(sp1 + 1, sp2 - sp1 - 1);
    }

    size_t hdr_end = req.find("\r\n\r\n");
    std::string header_block = (hdr_end == std::string::npos) ? req : req.substr(0, hdr_end);

    if (auto upg = find_http_header(header_block, "upgrade");
        upg.has_value() && common::to_lower_copy(*upg) == "websocket") {
        {
            std::lock_guard<std::mutex> lk(clients_mu_);
            active_http_fds_.erase(fd);
        }
        guard.active = false;
        handle_websocket_session(fd, header_block, target_url);
        return;
    }

    // Read full HTTP body when Content-Length is present
    std::string req_body;
    if (hdr_end != std::string::npos) {
        req_body = req.substr(hdr_end + 4);
        size_t content_len = 0;
        if (auto cl = find_http_header(header_block, "content-length"); cl.has_value()) {
            try { content_len = static_cast<size_t>(std::stoul(*cl)); } catch (...) { content_len = 0; }
        }
        constexpr size_t kMaxHttpBody = 512 * 1024;
        content_len = std::min(content_len, kMaxHttpBody);
        while (req_body.size() < content_len && running_.load()) {
            char extra[4096];
            size_t want = std::min(sizeof(extra), content_len - req_body.size());
            ssize_t r = ::recv(fd, extra, want, 0);
            if (r <= 0) break;
            req_body.append(extra, static_cast<size_t>(r));
        }
    }

    if (method == "OPTIONS") {
        std::string pre =
            "HTTP/1.1 204 No Content\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
            "Access-Control-Allow-Headers: Content-Type\r\n"
            "Access-Control-Max-Age: 86400\r\n"
            "Connection: close\r\n\r\n";
        send_all(fd, pre.data(), pre.size());
        ::close(fd);
        return;
    }

    std::string path_part = target_url;
    std::string query_part;
    if (auto qpos = target_url.find('?'); qpos != std::string::npos) {
        path_part = target_url.substr(0, qpos);
        query_part = target_url.substr(qpos + 1);
    }
    if (path_part.rfind("/api/v1/", 0) == 0) {
        path_part = "/api/" + path_part.substr(8);
    }

    HttpResponse res = route_http_request(method, path_part, parse_query(query_part), req_body);

    std::ostringstream http;
    http << "HTTP/1.1 " << res.status << "\r\n"
         << "Content-Type: " << res.content_type << "\r\n"
         << "Access-Control-Allow-Origin: *\r\n"
         << "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
         << "Access-Control-Allow-Headers: Content-Type\r\n"
         << "Content-Length: " << res.body.size() << "\r\n"
         << "Connection: close\r\n\r\n"
         << res.body;
    std::string out = http.str();
    send_all(fd, out.data(), out.size());
    ::close(fd);
}

}  // namespace opendof::adapters
