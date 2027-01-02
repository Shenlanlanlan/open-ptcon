#include "platform/platform.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <regex>
#include <signal.h>
#include <sstream>
#include <sys/wait.h>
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

class MacOsMdnsRegistration final : public MdnsRegistration {
public:
    explicit MacOsMdnsRegistration(pid_t pid) : pid_(pid) {}
    ~MacOsMdnsRegistration() override { stop(); }

    void stop() override {
        if (pid_ > 0) {
            kill(pid_, SIGTERM);
            int status = 0;
            for (int i = 0; i < 15; ++i) {
                pid_t r = waitpid(pid_, &status, WNOHANG);
                if (r == pid_ || r < 0) {
                    pid_ = -1;
                    return;
                }
                usleep(20000);
            }
            kill(pid_, SIGKILL);
            waitpid(pid_, &status, 0);
            pid_ = -1;
        }
    }

private:
    pid_t pid_{-1};
};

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

        // Briefly browse `_EuDOF-<LocalHostName>._tcp` to capture Pro Tools' advertised Host_ID MAC string.
        int pipefd[2];
        if (pipe(pipefd) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                close(pipefd[0]);
                dup2(pipefd[1], STDOUT_FILENO);
                close(pipefd[1]);
                execlp("dns-sd", "dns-sd", "-B", info.service_type.c_str(), "local.", nullptr);
                _exit(127);
            } else if (pid > 0) {
                close(pipefd[1]);
                usleep(450000);
                kill(pid, SIGTERM);
                std::string browse_out;
                char buf[512];
                ssize_t n = 0;
                while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
                    browse_out.append(buf, static_cast<size_t>(n));
                }
                close(pipefd[0]);
                int st = 0;
                waitpid(pid, &st, 0);
                const std::regex mac_re(R"(([0-9A-F]{2}(?:-[0-9A-F]{2}){5}))");
                std::smatch m;
                if (std::regex_search(browse_out, m, mac_re)) {
                    info.host_mac_id = m[1].str();
                }
            } else {
                close(pipefd[0]);
                close(pipefd[1]);
            }
        }
        return info;
    }

    std::unique_ptr<MdnsRegistration> register_mdns_service(
        const std::string& service_name,
        const std::string& service_type,
        uint16_t port,
        const std::string& host_mac_id,
        uint32_t orb_num) const override {
        pid_t pid = fork();
        if (pid == 0) {
            const std::string port_s = std::to_string(port);
            const std::string host_kv = "Host_ID=" + host_mac_id;
            const std::string net_kv = "NET_ADDR=127.0.0.1:" + port_s;
            const std::string orb_kv = "ORB=" + std::to_string(orb_num);
            const std::string rp_kv = "RP=" + std::to_string(port + 1);
            freopen("/dev/null", "w", stdout);
            freopen("/dev/null", "w", stderr);
            execlp("dns-sd", "dns-sd", "-R",
                   service_name.c_str(),
                   service_type.c_str(),
                   "local.",
                   port_s.c_str(),
                   "EuCon_BE_Ver=2",
                   host_kv.c_str(),
                   "IP_Address=127.0.0.1",
                   net_kv.c_str(),
                   orb_kv.c_str(),
                   rp_kv.c_str(),
                   nullptr);
            _exit(127);
        }
        return std::make_unique<MacOsMdnsRegistration>(pid);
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
