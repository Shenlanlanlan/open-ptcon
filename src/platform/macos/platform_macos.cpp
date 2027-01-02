#include "platform/platform.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dns_sd.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <regex>
#include <sstream>
#include <unistd.h>
#include <vector>

namespace opendof::platform {
namespace {

std::string run_capture(const std::string& cmd) {
    std::string out;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return out;
    char buf[512];
    while (fgets(buf, sizeof(buf), pipe) != nullptr) {
        out += buf;
    }
    pclose(pipe);
    return out;
}

std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

// Native macOS Bonjour registration via libSystem <dns_sd.h> (ZERO child dns-sd process!).
// Because registration is bound to an in-process mDNSResponder socket, even SIGKILL or sudden crash
// causes the macOS kernel to close the socket and instantly unregister the service (<1ms),
// preventing ghost callback ports that make Pro Tools flash red on its EUCON indicator!
class MacOsMdnsRegistration final : public MdnsRegistration {
public:
    explicit MacOsMdnsRegistration(DNSServiceRef ref) : ref_(ref) {}
    ~MacOsMdnsRegistration() override { stop(); }

    void stop() override {
        if (ref_) {
            DNSServiceRefDeallocate(ref_);
            ref_ = nullptr;
        }
    }

private:
    DNSServiceRef ref_{nullptr};
};

struct BrowseCtx {
    std::string found_mac;
};

void DNSSD_API on_browse_reply(DNSServiceRef /*sdRef*/,
                               DNSServiceFlags /*flags*/,
                               uint32_t /*interfaceIndex*/,
                               DNSServiceErrorType errorCode,
                               const char* serviceName,
                               const char* /*regtype*/,
                               const char* /*replyDomain*/,
                               void* context) {
    if (errorCode != kDNSServiceErr_NoError || !serviceName || !context) return;
    auto* ctx = static_cast<BrowseCtx*>(context);
    if (!ctx->found_mac.empty()) return;
    static const std::regex mac_re(R"(([0-9A-F]{2}(?:-[0-9A-F]{2}){5}))");
    std::cmatch m;
    if (std::regex_search(serviceName, m, mac_re)) {
        ctx->found_mac = m[1].str();
    }
}

class MacOsPlatform final : public IPlatform {
public:
    bool is_eucon_runtime_installed() const override {
        std::error_code ec;
        return std::filesystem::exists(eucon_runtime_expected_path(), ec);
    }

    std::string eucon_runtime_expected_path() const override {
        return "/usr/local/lib/libEuCon2.dylib";
    }

    EuconPeerStatus detect_eucon_peers() const override {
        EuconPeerStatus st;
        st.protools_running = !trim(run_capture("pgrep -x 'Pro Tools' 2>/dev/null")).empty();
        st.eucontrol_running = !trim(run_capture("pgrep -x 'EuControl' 2>/dev/null")).empty();
        st.mc_client_running = !trim(run_capture("pgrep -x 'MC_Client' 2>/dev/null")).empty();
        return st;
    }

    std::optional<uint16_t> find_protools_eudof_port() const override {
        const std::string pid_out = trim(run_capture("pgrep -x 'Pro Tools' 2>/dev/null"));
        if (pid_out.empty()) return std::nullopt;
        std::istringstream iss(pid_out);
        std::string first_pid;
        std::getline(iss, first_pid);
        first_pid = trim(first_pid);
        if (first_pid.empty()) return std::nullopt;

        const std::string lsof_out = run_capture(
            "lsof -nP -iTCP -sTCP:LISTEN -a -p " + first_pid + " 2>/dev/null");
        const std::regex re(R"(127\.0\.0\.1:(\d+)\s+\(LISTEN\))");
        std::smatch m;
        std::string::const_iterator search_start(lsof_out.cbegin());
        while (std::regex_search(search_start, lsof_out.cend(), m, re)) {
            int p = std::stoi(m[1].str());
            if (p != 31416 && p > 0 && p <= 65535) {
                return static_cast<uint16_t>(p);
            }
            search_start = m.suffix().first;
        }
        return std::nullopt;
    }

    MdnsHostInfo detect_mdns_host_info() const override {
        std::string local_host = trim(run_capture("scutil --get LocalHostName 2>/dev/null"));
        if (local_host.empty()) {
            char hn[256] = {};
            if (gethostname(hn, sizeof(hn) - 1) == 0) {
                local_host = hn;
            }
        }
        std::string clean_host;
        for (char c : local_host) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                clean_host.push_back(c);
            }
        }
        MdnsHostInfo info;
        info.service_type = "_EuDOF-" + clean_host + "._tcp";
        info.host_mac_id = "00-00-00-00-00-00";

        // Native in-process Bonjour browse (<dns_sd.h>, zero subprocesses!) to read Pro Tools' Host_ID MAC string.
        BrowseCtx ctx;
        DNSServiceRef bref = nullptr;
        if (DNSServiceBrowse(&bref, 0, kDNSServiceInterfaceIndexAny,
                             info.service_type.c_str(), "local.", &on_browse_reply, &ctx) == kDNSServiceErr_NoError &&
            bref != nullptr) {
            int fd = DNSServiceRefSockFD(bref);
            const int64_t deadline = monotonic_ms() + 450;
            while (ctx.found_mac.empty()) {
                int64_t rem = deadline - monotonic_ms();
                if (rem <= 0) break;
                pollfd pfd{fd, POLLIN, 0};
                int pr = ::poll(&pfd, 1, static_cast<int>(rem));
                if (pr > 0 && (pfd.revents & POLLIN)) {
                    if (DNSServiceProcessResult(bref) != kDNSServiceErr_NoError) break;
                } else {
                    break;
                }
            }
            DNSServiceRefDeallocate(bref);
        }
        if (!ctx.found_mac.empty()) {
            info.host_mac_id = ctx.found_mac;
        }
        return info;
    }

    std::unique_ptr<MdnsRegistration> register_mdns_service(
        const std::string& service_name,
        const std::string& service_type,
        uint16_t port,
        const std::string& host_mac_id,
        uint32_t orb_num) const override {
        TXTRecordRef txt;
        char txt_buf[256];
        TXTRecordCreate(&txt, sizeof(txt_buf), txt_buf);

        auto add_kv = [&](const char* k, const std::string& v) {
            TXTRecordSetValue(&txt, k, static_cast<uint8_t>(v.size()), v.data());
        };
        const std::string port_s = std::to_string(port);
        add_kv("EuCon_BE_Ver", "2");
        add_kv("Host_ID", host_mac_id);
        add_kv("IP_Address", "127.0.0.1");
        add_kv("NET_ADDR", "127.0.0.1:" + port_s);
        add_kv("ORB", std::to_string(orb_num));
        add_kv("RP", std::to_string(port + 1));

        DNSServiceRef ref = nullptr;
        DNSServiceErrorType err = DNSServiceRegister(
            &ref,
            0,
            kDNSServiceInterfaceIndexAny,
            service_name.c_str(),
            service_type.c_str(),
            "local.",
            nullptr,
            htons(port),
            TXTRecordGetLength(&txt),
            TXTRecordGetBytesPtr(&txt),
            nullptr,
            nullptr);
        TXTRecordDeallocate(&txt);
        if (err != kDNSServiceErr_NoError || !ref) {
            return std::make_unique<MacOsMdnsRegistration>(nullptr);
        }
        return std::make_unique<MacOsMdnsRegistration>(ref);
    }

    std::filesystem::path user_data_dir() const override {
        const char* home = std::getenv("HOME");
        if (home && *home) {
            return std::filesystem::path(home) / "Library" / "Application Support" / "opendof-bridge";
        }
        return std::filesystem::current_path() / ".opendof-bridge";
    }

    std::string local_lan_ipv4() const override {
        struct ifaddrs* ifaddr = nullptr;
        if (getifaddrs(&ifaddr) != 0 || !ifaddr) return "127.0.0.1";
        std::string found = "127.0.0.1";
        for (auto* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            char ip[INET_ADDRSTRLEN] = {};
            auto* sin = reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr);
            inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            std::string s(ip);
            if (s.rfind("127.", 0) == 0 || s.rfind("169.254.", 0) == 0) continue;
            found = s;
            break;
        }
        freeifaddrs(ifaddr);
        return found;
    }

    int64_t monotonic_ms() const override {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }
};

}  // namespace

std::unique_ptr<IPlatform> create_default_platform() {
    return std::make_unique<MacOsPlatform>();
}

}  // namespace opendof::platform
