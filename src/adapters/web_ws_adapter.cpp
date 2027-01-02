#include "adapters/web_ws_adapter.hpp"

#include <arpa/inet.h>
#include <array>
#include <cstring>
#include <fstream>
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

}  // namespace

WebWsAdapter::WebWsAdapter(bridge::SurfaceBridge& bridge,
                           core::ICoreEngine& engine,
                           uint16_t http_port,
                           std::filesystem::path web_dir,
                           profiles::ProfileRegistry* profiles)
    : bridge_(bridge),
      engine_(engine),
      profiles_(profiles),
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

void WebWsAdapter::stop() {
    if (!running_.exchange(false)) return;
    if (accept_thread_.joinable()) accept_thread_.join();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
}

void WebWsAdapter::accept_loop() {
    while (running_.load()) {
        pollfd pfd{listen_fd_, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        sockaddr_in cli{};
        socklen_t clen = sizeof(cli);
        int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &clen);
        if (fd < 0) continue;
        std::thread(&WebWsAdapter::handle_client, this, fd).detach();
    }
}

bool WebWsAdapter::send_ws_text(int fd, const std::string& text) {
    std::lock_guard<std::mutex> lk(ws_send_mu_);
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
    std::vector<int> fds;
    {
        std::lock_guard<std::mutex> lk(ws_clients_mu_);
        fds.assign(ws_clients_.begin(), ws_clients_.end());
    }
    if (fds.empty()) return;
    std::string payload = osc_to_json(msg);
    for (int fd : fds) {
        send_ws_text(fd, payload);
    }
}

void WebWsAdapter::broadcast_control_event(const OscMessage& msg) {
    std::vector<int> fds;
    {
        std::lock_guard<std::mutex> lk(ws_clients_mu_);
        fds.assign(ws_control_clients_.begin(), ws_control_clients_.end());
    }
    if (fds.empty()) return;
    std::string payload = osc_to_json(msg);
    for (int fd : fds) {
        send_ws_text(fd, payload);
    }
}

void WebWsAdapter::handle_client(int fd) {
    char req_buf[4096];
    ssize_t n = ::recv(fd, req_buf, sizeof(req_buf) - 1, 0);
    if (n <= 0) {
        ::close(fd);
        return;
    }
    req_buf[n] = '\0';
    std::string req(req_buf, static_cast<size_t>(n));

    // Parse WebSocket query parameters (`?role=control` or `?id=mixer-1`) so management/panner pages
    // NEVER register as fake mixer consoles, and named consoles keep persistent identity across reloads!
    std::string ws_role = "surface";
    std::string ws_custom_id;
    {
        size_t sp1 = req.find(' ');
        size_t sp2 = (sp1 != std::string::npos) ? req.find(' ', sp1 + 1) : std::string::npos;
        if (sp1 != std::string::npos && sp2 != std::string::npos) {
            std::string ws_url = req.substr(sp1 + 1, sp2 - sp1 - 1);
            if (auto qp = ws_url.find('?'); qp != std::string::npos) {
                std::string qs = ws_url.substr(qp + 1);
                size_t p = 0;
                while (p < qs.size()) {
                    size_t amp = qs.find('&', p);
                    std::string kv = (amp == std::string::npos) ? qs.substr(p) : qs.substr(p, amp - p);
                    size_t eq = kv.find('=');
                    if (eq != std::string::npos) {
                        std::string k = kv.substr(0, eq);
                        std::string v = kv.substr(eq + 1);
                        if (k == "role") ws_role = v;
                        else if (k == "id") {
                            for (char c : v) {
                                if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == ':') {
                                    ws_custom_id.push_back(c);
                                }
                            }
                            if (ws_custom_id.size() > 32) ws_custom_id.resize(32);
                        }
                    }
                    if (amp == std::string::npos) break;
                    p = amp + 1;
                }
            }
        }
    }

    if (req.find("Upgrade: websocket") != std::string::npos ||
        req.find("Upgrade: WebSocket") != std::string::npos) {
        auto kpos = req.find("Sec-WebSocket-Key:");
        if (kpos == std::string::npos) {
            ::close(fd);
            return;
        }
        auto kend = req.find("\r\n", kpos);
        std::string key = req.substr(kpos + 18, kend - (kpos + 18));
        while (!key.empty() && key.front() == ' ') key.erase(key.begin());
        auto digest = sha1_bytes(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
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

        const bool is_control_only = (ws_role == "control");
        {
            std::lock_guard<std::mutex> lk(ws_clients_mu_);
            ws_clients_.insert(fd);
            if (is_control_only) ws_control_clients_.insert(fd);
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
            bridge_.register_device(cfg, [this, fd, dev_id](const bridge::BridgeAction& act) {
                std::vector<OscMessage> msgs = profiles_
                    ? profiles_->translate_outbound(bridge_.get_device_profile(dev_id), act)
                    : bridge_action_to_osc(act);
                for (const auto& om : msgs) {
                    send_ws_text(fd, osc_to_json(om));
                }
            });
        } else {
            // Control/panner client: still receive host state immediately without taking a mixer strip slot!
            send_ws_text(fd, osc_to_json({"/bridge/state", {core::host_state_name(engine_.host_state())}}));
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
                    // Low-latency Surround / Atmos Panner direct WebSocket controls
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
                                    send_ws_text(fd, osc_to_json({"/panner/error", {r.status, r.detail}}));
                                }
                            } else if (om->address == "/panner/param/oneshot" && om->args.size() >= 3) {
                                bool allow_sz = (om->args.size() >= 4 && as_int(om->args[3]) != 0);
                                auto r = engine_.set_pan_param_value(
                                    tk, as_str(om->args[1]), static_cast<uint32_t>(std::max(0, as_int(om->args[2]))), true, allow_sz);
                                if (!r.ok && r.status == "blocked_by_size") {
                                    send_ws_text(fd, osc_to_json({"/panner/error", {r.status, r.detail}}));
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
            std::lock_guard<std::mutex> lk(ws_clients_mu_);
            ws_clients_.erase(fd);
            ws_control_clients_.erase(fd);
        }
        if (!is_control_only) {
            bridge_.unregister_device(dev_id);
        }
        ::close(fd);
        return;
    }

    // Simple HTTP endpoints: `/api/*` JSON API and `/` -> `web-test/index.html`
    auto json_esc = [](const std::string& s) {
        std::string o;
        o.reserve(s.size() + 8);
        for (char c : s) {
            if (c == '\"') o += "\\\"";
            else if (c == '\\') o += "\\\\";
            else if (c == '\n') o += "\\n";
            else if (c == '\r') o += "\\r";
            else if (c == '\t') o += "\\t";
            else if (static_cast<unsigned char>(c) >= 32) o.push_back(c);
        }
        return o;
    };
    auto url_decode = [](const std::string& s) {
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
    };
    auto parse_query = [&](const std::string& qs) {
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
    };
    auto parse_slot_idx = [](const std::string& s) -> int {
        if (s.size() == 1) {
            if (s[0] >= 'a' && s[0] <= 'j') return s[0] - 'a';
            if (s[0] >= 'A' && s[0] <= 'J') return s[0] - 'A';
        }
        try { return std::stoi(s); } catch (...) { return -1; }
    };

    // Parse HTTP method, URL, and full POST body (if Content-Length is present)
    std::string method;
    std::string target_url;
    size_t sp1 = req.find(' ');
    if (sp1 != std::string::npos) {
        method = req.substr(0, sp1);
        size_t sp2 = req.find(' ', sp1 + 1);
        if (sp2 != std::string::npos) target_url = req.substr(sp1 + 1, sp2 - sp1 - 1);
    }

    std::string req_body;
    size_t hdr_end = req.find("\r\n\r\n");
    if (hdr_end != std::string::npos) {
        req_body = req.substr(hdr_end + 4);
        size_t content_len = 0;
        std::string hdrs_low = req.substr(0, hdr_end);
        for (char& c : hdrs_low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        auto cl_pos = hdrs_low.find("content-length:");
        if (cl_pos != std::string::npos) {
            auto cl_end = hdrs_low.find("\r\n", cl_pos);
            std::string cl_val = hdrs_low.substr(cl_pos + 15, cl_end == std::string::npos ? std::string::npos : (cl_end - (cl_pos + 15)));
            try { content_len = static_cast<size_t>(std::stoul(cl_val)); } catch (...) { content_len = 0; }
        }
        constexpr size_t kMaxHttpBody = 512 * 1024;
        content_len = std::min(content_len, kMaxHttpBody);
        while (req_body.size() < content_len) {
            char extra[4096];
            size_t want = std::min(sizeof(extra), content_len - req_body.size());
            ssize_t r = ::recv(fd, extra, want, 0);
            if (r <= 0) break;
            req_body.append(extra, static_cast<size_t>(r));
        }
    }

    std::string path_part = target_url;
    std::string query_part;
    if (auto qpos = target_url.find('?'); qpos != std::string::npos) {
        path_part = target_url.substr(0, qpos);
        query_part = target_url.substr(qpos + 1);
    }
    // Support CORS preflight for decoupled desktop / web frontends (Tauri, Electron, SwiftUI, Vite, etc.)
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

    // Versioned Control Plane API normalization: /api/v1/... -> /api/...
    if (path_part.rfind("/api/v1/", 0) == 0) {
        path_part = "/api/" + path_part.substr(8);
    }
    auto qparams = parse_query(query_part);

    std::string http_status = "200 OK";
    std::string body;
    std::string ctype = "text/html; charset=utf-8";
    if (path_part == "/api/info") {
        ctype = "application/json; charset=utf-8";
        std::ostringstream js;
        js << "{\"service\":\"open-ptcon\",\"api_version\":1,\"headless\":" << (web_dir_.empty() ? "true" : "false")
           << ",\"ws_path\":\"/ws\",\"endpoints\":["
           << "\"/api/v1/info\",\"/api/v1/diagnostics\",\"/api/v1/coexistence\",\"/api/v1/tracks\","
           << "\"/api/v1/devices\",\"/api/v1/device/config\",\"/api/v1/profiles\","
           << "\"/api/v1/profiles/import\",\"/api/v1/profiles/reload\",\"/api/v1/profiles/delete\"]}";
        body = js.str();
    } else if (path_part == "/api/coexistence") {
        ctype = "application/json; charset=utf-8";
        if (method == "POST") {
            auto pr = profiles::parse_json(req_body);
            if (pr.ok && pr.value.is_object()) {
                std::string m = pr.value.get_string("mode");
                if (!m.empty()) engine_.set_coexistence_mode(core::parse_coexistence_mode(m));
            } else if (qparams.count("mode")) {
                engine_.set_coexistence_mode(core::parse_coexistence_mode(qparams["mode"]));
            }
            auto st = engine_.coexistence_status();
            broadcast_ws_event({"/bridge/coexistence_changed",
                                {core::coexistence_mode_name(st.mode),
                                 static_cast<int32_t>(st.bank_link_write_suppressed ? 1 : 0)}});
        }
        auto st = engine_.coexistence_status();
        std::ostringstream js;
        js << "{\"ok\":true"
           << ",\"mode\":\"" << core::coexistence_mode_name(st.mode) << "\""
           << ",\"protools_running\":" << (st.protools_running ? "true" : "false")
           << ",\"eucontrol_running\":" << (st.eucontrol_running ? "true" : "false")
           << ",\"mc_client_running\":" << (st.mc_client_running ? "true" : "false")
           << ",\"bank_link_write_suppressed\":" << (st.bank_link_write_suppressed ? "true" : "false")
           << ",\"our_node_id\":" << st.our_node_id
           << ",\"our_mdns_service\":\"" << json_esc(st.our_mdns_service) << "\""
           << ",\"daw_leftmost_track_idx\":" << st.daw_leftmost_track_idx
           << ",\"daw_leftmost_track_name\":\"" << json_esc(st.daw_leftmost_track_name) << "\""
           << ",\"daw_leftmost_raw_pid\":\"" << json_esc(st.daw_leftmost_raw_pid) << "\""
           << ",\"daw_attention_track_idx\":" << st.daw_attention_track_idx
           << ",\"daw_attention_track_name\":\"" << json_esc(st.daw_attention_track_name) << "\""
           << ",\"daw_focus_track_idx\":" << st.daw_focus_track_idx
           << ",\"daw_focus_track_name\":\"" << json_esc(st.daw_focus_track_name) << "\""
           << ",\"recent_node_callbacks\":[";
        for (size_t i = 0; i < st.recent_node_callbacks.size(); ++i) {
            if (i) js << ",";
            js << "\"" << json_esc(st.recent_node_callbacks[i]) << "\"";
        }
        js << "]}";
        body = js.str();
    } else if (path_part == "/api/diagnostics") {
        body = engine_.diagnostics_json();
        ctype = "application/json; charset=utf-8";
    } else if (path_part == "/api/tracks") {
        ctype = "application/json; charset=utf-8";
        auto trks = engine_.tracks();
        std::ostringstream js;
        js << "{\"count\":" << trks.size() << ",\"tracks\":[";
        for (size_t i = 0; i < trks.size(); ++i) {
            if (i) js << ",";
            const auto& t = trks[i];
            js << "{\"index\":" << t.index
               << ",\"name\":\"" << json_esc(t.name) << "\""
               << ",\"guid\":\"" << json_esc(t.key.guid) << "\""
               << ",\"fader_norm\":" << t.fader_norm
               << ",\"fader_text\":\"" << json_esc(t.fader_text) << "\""
               << ",\"mute\":" << (t.mute ? "true" : "false")
               << ",\"solo\":" << (t.solo ? "true" : "false")
               << ",\"selected\":" << (t.selected ? "true" : "false")
               << ",\"rec_arm\":" << (t.rec_arm ? "true" : "false")
               << ",\"channel_format\":\"" << json_esc(t.channel_format) << "\""
               << ",\"output_routing\":\"" << json_esc(t.output_routing) << "\""
               << ",\"color_hex\":\"" << json_esc(t.color_hex) << "\""
               << ",\"has_panner_2d\":" << (t.p23_map.count(56u) > 0 ? "true" : "false")
               << ",\"automation_mode\":\"" << json_esc(t.automation_mode) << "\"}";
        }
        js << "]}";
        body = js.str();
    } else if (path_part == "/api/commands") {
        ctype = "application/json; charset=utf-8";
        bool force = (qparams.count("refresh") && qparams["refresh"] == "1");
        auto cmds = engine_.list_commands(force);
        std::string filter = qparams.count("q") ? qparams["q"] : "";
        std::string low_f = filter;
        std::transform(low_f.begin(), low_f.end(), low_f.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::ostringstream js;
        js << "{\"total\":" << cmds.size() << ",\"matches\":[";
        size_t emitted = 0;
        for (const auto& c : cmds) {
            if (!low_f.empty()) {
                std::string lp = c.path;
                std::transform(lp.begin(), lp.end(), lp.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                if (lp.find(low_f) == std::string::npos) continue;
            }
            if (emitted >= 50 && low_f.empty()) break;
            if (emitted++) js << ",";
            js << "{\"path\":\"" << json_esc(c.path) << "\",\"hid\":" << c.handle_id << "}";
        }
        js << "]}";
        body = js.str();
    } else if (path_part == "/api/exec") {
        ctype = "application/json; charset=utf-8";
        auto r = engine_.execute_command(qparams["q"]);
        std::ostringstream js;
        js << "{\"ok\":" << (r.ok ? "true" : "false")
           << ",\"status\":\"" << json_esc(r.status) << "\""
           << ",\"command\":\"" << json_esc(r.plugin_name) << "\"}";
        body = js.str();
    } else if (path_part.rfind("/api/track/", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        std::string rest = path_part.substr(11);
        size_t s1 = rest.find('/');
        int tidx = -1;
        std::string sub;
        if (s1 != std::string::npos) {
            try { tidx = std::stoi(rest.substr(0, s1)); } catch (...) {}
            sub = rest.substr(s1 + 1);
        }
        auto trks = engine_.tracks();
        if (tidx < 0 || static_cast<size_t>(tidx) >= trks.size()) {
            body = "{\"ok\":false,\"status\":\"invalid_track_index\"}";
        } else {
            const auto& tk = trks[static_cast<size_t>(tidx)].key;
            std::ostringstream js;
            if (sub == "auto_mode") {
                if (qparams.count("set")) {
                    auto r = engine_.set_automation_mode(tk, qparams["set"]);
                    js << "{\"ok\":" << (r.ok ? "true" : "false")
                       << ",\"status\":\"" << json_esc(r.status) << "\""
                       << ",\"readback_index\":" << r.readback_index
                       << ",\"readback_label\":\"" << json_esc(r.readback_label) << "\"}";
                } else {
                    auto m = engine_.read_automation_mode(tk);
                    js << "{\"ok\":" << (m.has_value() ? "true" : "false")
                       << ",\"mode\":\"" << json_esc(m.value_or("")) << "\"}";
                }
            } else if (sub == "pan") {
                const auto& ts = trks[static_cast<size_t>(tidx)];
                auto params = engine_.get_pan_params(tk);
                js << "{\"track_index\":" << ts.index
                   << ",\"track_name\":\"" << json_esc(ts.name) << "\""
                   << ",\"channel_format\":\"" << json_esc(ts.channel_format) << "\""
                   << ",\"output_routing\":\"" << json_esc(ts.output_routing) << "\""
                   << ",\"color_hex\":\"" << json_esc(ts.color_hex) << "\""
                   << ",\"has_panner_2d\":" << (ts.p23_map.count(56u) > 0 ? "true" : "false")
                   << ",\"count\":" << params.size() << ",\"params\":[";
                for (size_t i = 0; i < params.size(); ++i) {
                    if (i) js << ",";
                    js << "{\"index\":" << params[i].index
                       << ",\"name\":\"" << json_esc(params[i].name) << "\""
                       << ",\"display\":\"" << json_esc(params[i].display) << "\""
                       << ",\"raw_int\":" << params[i].raw_int
                       << ",\"max_val\":" << params[i].max_val
                       << ",\"tsil_id\":" << params[i].tsil_id
                       << ",\"vt_guid\":\"" << json_esc(params[i].vt_guid) << "\""
                       << ",\"choices\":[";
                    for (size_t c = 0; c < params[i].choices.size(); ++c) {
                        if (c) js << ",";
                        js << "\"" << json_esc(params[i].choices[c]) << "\"";
                    }
                    js << "]}";
                }
                js << "]}";
            } else if (sub == "pan/set") {
                uint32_t raw_v = 0;
                try { raw_v = static_cast<uint32_t>(std::max(0, std::stoi(qparams["val"]))); } catch (...) {}
                bool allow_sz = (qparams.count("allow_size_zero") && qparams["allow_size_zero"] == "1");
                auto r = engine_.set_pan_param_value(tk, qparams["name"], raw_v, true, allow_sz);
                js << "{\"ok\":" << (r.ok ? "true" : "false")
                   << ",\"status\":\"" << json_esc(r.status) << "\""
                   << ",\"detail\":\"" << json_esc(r.detail) << "\""
                   << ",\"parameter\":\"" << json_esc(r.plugin_name) << "\""
                   << ",\"before\":\"" << json_esc(r.before_display) << "\""
                   << ",\"after\":\"" << json_esc(r.after_display) << "\"}";
            } else if (sub == "pan/xy") {
                int x = 50, y = 100;
                try { x = std::stoi(qparams["x"]); } catch (...) {}
                try { y = std::stoi(qparams["y"]); } catch (...) {}
                std::string ch = qparams.count("ch") ? qparams["ch"] : "auto";
                bool ok = engine_.set_pan_2d_xy(tk, x, y, true, ch);
                js << "{\"ok\":" << (ok ? "true" : "false") << ",\"x\":" << x << ",\"y\":" << y
                   << ",\"ch\":\"" << json_esc(ch) << "\"}";
            } else if (sub == "plugins") {
                auto plugs = engine_.list_track_plugins(tk);
                js << "{\"count\":" << plugs.size() << ",\"plugins\":[";
                for (size_t i = 0; i < plugs.size(); ++i) {
                    if (i) js << ",";
                    js << "{\"slot_index\":" << plugs[i].slot_index
                       << ",\"slot_letter\":\"" << plugs[i].slot_letter << "\""
                       << ",\"plugin_name\":\"" << json_esc(plugs[i].plugin_name) << "\""
                       << ",\"inactive\":" << (plugs[i].inactive ? "true" : "false")
                       << ",\"aax_fourcc\":\"" << json_esc(plugs[i].aax_fourcc) << "\"}";
                }
                js << "]}";
            } else if (sub.rfind("plugin/", 0) == 0) {
                std::string prest = sub.substr(7);
                size_t ps = prest.find('/');
                int slot_i = (ps != std::string::npos) ? parse_slot_idx(prest.substr(0, ps)) : -1;
                std::string pact = (ps != std::string::npos) ? prest.substr(ps + 1) : "";
                if (slot_i < 0 || slot_i > 9) {
                    js << "{\"ok\":false,\"status\":\"invalid_slot\"}";
                } else if (pact == "params") {
                    auto params = engine_.get_plugin_parameters(tk, static_cast<uint32_t>(slot_i));
                    js << "{\"count\":" << params.size() << ",\"params\":[";
                    for (size_t i = 0; i < params.size(); ++i) {
                        if (i) js << ",";
                        js << "{\"index\":" << params[i].index
                           << ",\"name\":\"" << json_esc(params[i].name) << "\""
                           << ",\"display\":\"" << json_esc(params[i].display) << "\""
                           << ",\"tsil_id\":" << params[i].tsil_id << "}";
                    }
                    js << "]}";
                } else if (pact == "param") {
                    int delta = 0;
                    try { delta = std::stoi(qparams["delta"]); } catch (...) {}
                    auto r = engine_.set_plugin_param_delta(tk, static_cast<uint32_t>(slot_i), qparams["name"], delta);
                    js << "{\"ok\":" << (r.ok ? "true" : "false")
                       << ",\"status\":\"" << json_esc(r.status) << "\""
                       << ",\"parameter\":\"" << json_esc(r.plugin_name) << "\""
                       << ",\"before\":\"" << json_esc(r.before_display) << "\""
                       << ",\"after\":\"" << json_esc(r.after_display) << "\"}";
                } else if (pact == "bypass") {
                    auto r = engine_.toggle_plugin_bypass(tk, static_cast<uint32_t>(slot_i));
                    js << "{\"ok\":" << (r.ok ? "true" : "false")
                       << ",\"status\":\"" << json_esc(r.status) << "\""
                       << ",\"plugin_name\":\"" << json_esc(r.plugin_name) << "\""
                       << ",\"detail\":\"" << json_esc(r.detail) << "\""
                       << ",\"bypassed_protocol\":"
                       << (r.bypassed_protocol.has_value() ? (*r.bypassed_protocol ? "true" : "false") : "null") << "}";
                } else if (pact == "window") {
                    bool open = (!qparams.count("open") || qparams["open"] != "0");
                    auto r = engine_.set_plugin_window(tk, static_cast<uint32_t>(slot_i), open);
                    js << "{\"ok\":" << (r.ok ? "true" : "false")
                       << ",\"status\":\"" << json_esc(r.status) << "\""
                       << ",\"plugin_name\":\"" << json_esc(r.plugin_name) << "\"}";
                } else if (pact == "catalog") {
                    bool mm = (qparams.count("multi_mono") && qparams["multi_mono"] == "1");
                    auto c = engine_.list_plugin_catalog(tk, static_cast<uint32_t>(slot_i), qparams["cat"], mm);
                    js << "{\"branch\":\"" << json_esc(c.branch) << "\",\"matched_category\":\""
                       << json_esc(c.matched_category) << "\",\"categories\":[";
                    for (size_t i = 0; i < c.categories.size(); ++i) {
                        if (i) js << ",";
                        js << "\"" << json_esc(c.categories[i]) << "\"";
                    }
                    js << "],\"plugins\":[";
                    for (size_t i = 0; i < c.plugins.size(); ++i) {
                        if (i) js << ",";
                        js << "\"" << json_esc(c.plugins[i]) << "\"";
                    }
                    js << "]}";
                } else if (pact == "mount") {
                    bool mm = (qparams.count("multi_mono") && qparams["multi_mono"] == "1");
                    auto r = engine_.mount_plugin(tk, static_cast<uint32_t>(slot_i), qparams["name"], qparams["cat"], mm);
                    js << "{\"ok\":" << (r.ok ? "true" : "false")
                       << ",\"status\":\"" << json_esc(r.status) << "\""
                       << ",\"plugin_name\":\"" << json_esc(r.plugin_name) << "\""
                       << ",\"category\":\"" << json_esc(r.detail) << "\"}";
                } else {
                    js << "{\"ok\":false,\"status\":\"unknown_plugin_action\"}";
                }
            } else if (sub == "sends") {
                auto sends = engine_.list_track_sends(tk);
                js << "{\"count\":" << sends.size() << ",\"sends\":[";
                for (size_t i = 0; i < sends.size(); ++i) {
                    if (i) js << ",";
                    js << "{\"slot_index\":" << sends[i].slot_index
                       << ",\"slot_letter\":\"" << sends[i].slot_letter << "\""
                       << ",\"destination\":\"" << json_esc(sends[i].destination) << "\""
                       << ",\"label\":\"" << json_esc(sends[i].label) << "\"}";
                }
                js << "]}";
            } else if (sub == "io_options") {
                std::string tgt = qparams.count("target") ? qparams["target"] : "output";
                int slot_i = qparams.count("slot") ? std::max(0, parse_slot_idx(qparams["slot"])) : 0;
                auto opts = engine_.list_io_assign_options(tk, tgt, static_cast<uint32_t>(slot_i));
                js << "{\"physical\":[";
                for (size_t i = 0; i < opts.physical.size(); ++i) {
                    if (i) js << ",";
                    js << "\"" << json_esc(opts.physical[i]) << "\"";
                }
                js << "],\"buses\":[";
                for (size_t i = 0; i < opts.buses.size(); ++i) {
                    if (i) js << ",";
                    js << "\"" << json_esc(opts.buses[i]) << "\"";
                }
                js << "]}";
            } else if (sub == "route") {
                std::string tgt = qparams.count("target") ? qparams["target"] : "send";
                int slot_i = qparams.count("slot") ? std::max(0, parse_slot_idx(qparams["slot"])) : 0;
                int delta = 1;
                if (qparams.count("delta")) { try { delta = std::stoi(qparams["delta"]); } catch (...) {} }
                auto r = engine_.assign_io_or_send(tk, tgt, qparams["cat"], delta, static_cast<uint32_t>(slot_i));
                js << "{\"ok\":" << (r.ok ? "true" : "false")
                   << ",\"status\":\"" << json_esc(r.status) << "\""
                   << ",\"category\":\"" << json_esc(r.category) << "\""
                   << ",\"after_destination\":\""
                   << json_esc(r.after_send.has_value() ? r.after_send->destination : "") << "\"}";
            } else if (sub.rfind("send/", 0) == 0) {
                std::string srest = sub.substr(5);
                size_t ss = srest.find('/');
                int slot_i = (ss != std::string::npos) ? parse_slot_idx(srest.substr(0, ss)) : -1;
                std::string sact = (ss != std::string::npos) ? srest.substr(ss + 1) : "";
                if (slot_i >= 0 && slot_i <= 9 && sact == "level") {
                    int delta = 0;
                    try { delta = std::stoi(qparams["delta"]); } catch (...) {}
                    auto r = engine_.set_send_level_delta(tk, static_cast<uint32_t>(slot_i), delta);
                    js << "{\"ok\":" << (r.ok ? "true" : "false")
                       << ",\"status\":\"" << json_esc(r.status) << "\""
                       << ",\"destination\":\"" << json_esc(r.plugin_name) << "\""
                       << ",\"after\":\"" << json_esc(r.after_display) << "\"}";
                } else {
                    js << "{\"ok\":false,\"status\":\"invalid_send_action\"}";
                }
            } else {
                js << "{\"ok\":false,\"status\":\"unknown_track_endpoint\"}";
            }
            body = js.str();
        }
    } else if (path_part == "/api/profiles") {
        ctype = "application/json; charset=utf-8";
        std::ostringstream js;
        if (!profiles_) {
            js << "{\"count\":0,\"profiles\":[]}";
        } else {
            auto profs = profiles_->list_profiles();
            js << "{\"count\":" << profs.size() << ",\"profiles\":[";
            for (size_t i = 0; i < profs.size(); ++i) {
                if (i) js << ",";
                const auto& p = profs[i];
                js << "{\"id\":\"" << json_esc(p.id) << "\""
                   << ",\"name\":\"" << json_esc(p.name) << "\""
                   << ",\"version\":\"" << json_esc(p.version) << "\""
                   << ",\"author\":\"" << json_esc(p.author) << "\""
                   << ",\"description\":\"" << json_esc(p.description) << "\""
                   << ",\"transport\":\"" << json_esc(p.transport) << "\""
                   << ",\"default_bank_size\":" << p.default_bank_size
                   << ",\"default_meter_fps\":" << p.default_meter_fps
                   << ",\"fallback_default_osc\":" << (p.fallback_default_osc ? "true" : "false")
                   << ",\"builtin\":" << (p.builtin ? "true" : "false")
                   << ",\"route_count\":" << p.routes.size()
                   << ",\"routes\":[";
                for (size_t ri = 0; ri < p.routes.size(); ++ri) {
                    if (ri) js << ",";
                    const auto& rt = p.routes[ri];
                    js << "{\"osc\":\"" << json_esc(rt.osc_pattern) << "\""
                       << ",\"action\":\"" << json_esc(rt.action_name) << "\""
                       << ",\"dir\":\"" << json_esc(rt.dir) << "\"";
                    if (!rt.command.empty()) js << ",\"command\":\"" << json_esc(rt.command) << "\"";
                    js << "}";
                }
                js << "]}";
            }
            js << "]}";
        }
        body = js.str();
    } else if (path_part == "/api/profiles/import") {
        ctype = "application/json; charset=utf-8";
        if (!profiles_) {
            http_status = "503 Service Unavailable";
            body = "{\"ok\":false,\"error\":\"profile registry unavailable\"}";
        } else {
            auto r = profiles_->import_profile_json(req_body, true);
            if (!r.ok) http_status = "400 Bad Request";
            else broadcast_ws_event({"/bridge/profiles_changed", {static_cast<int32_t>(profiles_->list_profiles().size())}});
            std::ostringstream js;
            js << "{\"ok\":" << (r.ok ? "true" : "false")
               << ",\"profile_id\":\"" << json_esc(r.profile_id) << "\""
               << ",\"route_count\":" << r.route_count
               << ",\"error\":\"" << json_esc(r.error) << "\"}";
            body = js.str();
        }
    } else if (path_part == "/api/profiles/reload") {
        ctype = "application/json; charset=utf-8";
        if (!profiles_) {
            body = "{\"ok\":false,\"count\":0}";
        } else {
            size_t cnt = profiles_->reload_from_disk();
            broadcast_ws_event({"/bridge/profiles_changed", {static_cast<int32_t>(cnt)}});
            body = "{\"ok\":true,\"count\":" + std::to_string(cnt) + "}";
        }
    } else if (path_part == "/api/profiles/delete") {
        ctype = "application/json; charset=utf-8";
        std::string pid = qparams.count("id") ? qparams["id"] : "";
        if (pid.empty() && !req_body.empty()) {
            auto pr = profiles::parse_json(req_body);
            if (pr.ok && pr.value.is_object()) pid = pr.value.get_string("id");
        }
        std::string derr;
        bool ok = profiles_ && profiles_->delete_profile(pid, &derr);
        if (ok && profiles_) {
            broadcast_ws_event({"/bridge/profiles_changed", {static_cast<int32_t>(profiles_->list_profiles().size())}});
        } else {
            http_status = "400 Bad Request";
        }
        body = std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"error\":\"" + json_esc(derr) + "\"}";
    } else if (path_part == "/api/devices") {
        ctype = "application/json; charset=utf-8";
        auto devs = bridge_.list_devices();
        std::ostringstream js;
        js << "{\"count\":" << devs.size() << ",\"devices\":[";
        for (size_t i = 0; i < devs.size(); ++i) {
            if (i) js << ",";
            const auto& d = devs[i];
            js << "{\"device_id\":\"" << json_esc(d.cfg.device_id) << "\""
               << ",\"profile_id\":\"" << json_esc(d.cfg.profile_id) << "\""
               << ",\"transport\":\"" << json_esc(d.cfg.transport) << "\""
               << ",\"bank_size\":" << d.cfg.bank_size
               << ",\"bank_offset\":" << d.cfg.bank_offset
               << ",\"follow_mode\":\"" << bridge::follow_mode_name(d.cfg.follow_mode) << "\""
               << ",\"bank_group\":\"" << json_esc(d.cfg.bank_group) << "\""
               << ",\"group_order\":" << d.cfg.group_order
               << ",\"s1_track_offset\":" << d.cfg.s1_track_offset
               << ",\"bank_link_pt\":" << (d.cfg.bank_link_pt ? "true" : "false")
               << ",\"meter_min_interval_ms\":" << d.cfg.meter_min_interval_ms
               << ",\"dropped_backpressure\":" << d.dropped_backpressure
               << ",\"active_gestures\":" << d.active_gestures << "}";
        }
        js << "]}";
        body = js.str();
    } else if (path_part == "/api/device/config") {
        ctype = "application/json; charset=utf-8";
        auto pr = profiles::parse_json(req_body);
        if (!pr.ok || !pr.value.is_object()) {
            body = "{\"ok\":false,\"error\":\"invalid JSON body\"}";
        } else {
            std::string dev_id = pr.value.get_string("device_id");
            bridge::DeviceConfigPatch patch;
            if (const auto* v = pr.value.get("profile_id"); v && v->is_string()) {
                std::string pid = v->as_string();
                if (profiles_ && !profiles_->has_profile(pid)) {
                    body = "{\"ok\":false,\"error\":\"unknown profile_id: " + json_esc(pid) + "\"}";
                    goto send_http;
                }
                patch.profile_id = pid;
            }
            if (const auto* v = pr.value.get("follow_mode"); v && v->is_string()) {
                patch.follow_mode = bridge::parse_follow_mode(v->as_string());
            }
            if (const auto* v = pr.value.get("bank_group"); v && v->is_string()) {
                patch.bank_group = v->as_string();
            }
            if (const auto* v = pr.value.get("group_order"); v && v->is_number()) {
                patch.group_order = static_cast<int32_t>(v->as_int());
            }
            if (const auto* v = pr.value.get("s1_track_offset"); v && v->is_number()) {
                patch.s1_track_offset = static_cast<int32_t>(v->as_int());
            }
            if (const auto* v = pr.value.get("bank_size"); v && v->is_number()) {
                patch.bank_size = static_cast<uint32_t>(std::clamp<int64_t>(v->as_int(), 1, 64));
            }
            if (const auto* v = pr.value.get("bank_offset"); v && v->is_number()) {
                patch.bank_offset = static_cast<uint32_t>(std::max<int64_t>(0, v->as_int()));
            }
            if (const auto* v = pr.value.get("bank_link_pt"); v && (v->is_bool() || v->is_number())) {
                patch.bank_link_pt = v->as_bool();
            }
            if (const auto* v = pr.value.get("meter_fps"); v && v->is_number()) {
                int64_t fps = std::clamp<int64_t>(v->as_int(), 0, 120);
                patch.meter_min_interval_ms = fps > 0 ? (1000 / fps) : 0;
            }
            bool ok = bridge_.update_device_config(dev_id, patch);
            if (!ok) {
                body = "{\"ok\":false,\"error\":\"device not found\"}";
            } else {
                auto cfg = bridge_.get_device_view(dev_id);
                std::ostringstream js;
                js << "{\"ok\":true,\"device\":{\"device_id\":\"" << json_esc(cfg.device_id) << "\""
                   << ",\"profile_id\":\"" << json_esc(cfg.profile_id) << "\""
                   << ",\"bank_size\":" << cfg.bank_size
                   << ",\"bank_offset\":" << cfg.bank_offset
                   << ",\"follow_mode\":\"" << bridge::follow_mode_name(cfg.follow_mode) << "\""
                   << ",\"bank_group\":\"" << json_esc(cfg.bank_group) << "\""
                   << ",\"group_order\":" << cfg.group_order
                   << ",\"bank_link_pt\":" << (cfg.bank_link_pt ? "true" : "false") << "}}";
                body = js.str();
            }
        }
    } else if (web_dir_.empty()) {
        // Headless Control Plane mode: no static HTML served; return API discovery JSON!
        ctype = "application/json; charset=utf-8";
        body = "{\"service\":\"open-ptcon\",\"headless\":true,\"api_base\":\"/api/v1\",\"ws\":\"/ws\"}";
    } else if (path_part == "/devices" || path_part == "/devices.html") {
        std::ifstream ifs(web_dir_ / "devices.html");
        if (ifs) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            body = ss.str();
        } else {
            body = "<h1>devices.html not found</h1>";
        }
    } else if (path_part == "/panner" || path_part == "/panner.html") {
        std::ifstream ifs(web_dir_ / "panner.html");
        if (ifs) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            body = ss.str();
        } else {
            body = "<h1>panner.html not found</h1>";
        }
    } else {
        std::ifstream ifs(web_dir_ / "index.html");
        if (ifs) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            body = ss.str();
        } else {
            body = "<h1>opendof-bridge running</h1><p>web-test/index.html not found.</p>";
        }
    }
send_http:
    std::ostringstream http;
    http << "HTTP/1.1 " << http_status << "\r\n"
         << "Content-Type: " << ctype << "\r\n"
         << "Access-Control-Allow-Origin: *\r\n"
         << "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
         << "Access-Control-Allow-Headers: Content-Type\r\n"
         << "Content-Length: " << body.size() << "\r\n"
         << "Connection: close\r\n\r\n"
         << body;
    std::string out = http.str();
    send_all(fd, out.data(), out.size());
    ::close(fd);
}

}  // namespace opendof::adapters
