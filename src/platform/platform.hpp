#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace opendof::platform {

struct MdnsHostInfo {
    std::string service_type;  // e.g. "_EuDOF-<LocalHostName>._tcp"
    std::string host_mac_id;   // e.g. "00-11-22-33-44-55"
};

struct EuconPeerStatus {
    bool protools_running{false};
    bool eucontrol_running{false};
    bool mc_client_running{false};
};

class MdnsRegistration {
public:
    virtual ~MdnsRegistration() = default;
    virtual void stop() = 0;
};

// OS abstraction boundary (macOS implemented first; Windows stub preserves clean portability).
class IPlatform {
public:
    virtual ~IPlatform() = default;

    // Existence check ONLY — opendof-bridge NEVER links, bundles, or dlopens Avid's closed library.
    virtual bool is_eucon_runtime_installed() const = 0;
    virtual std::string eucon_runtime_expected_path() const = 0;

    // Detect co-resident EUCON host / official Avid EuControl processes (for M4 S1 coexistence).
    virtual EuconPeerStatus detect_eucon_peers() const = 0;

    // Discover Pro Tools' local loopback EuDOF TCP port (excluding PTSL 31416).
    virtual std::optional<uint16_t> find_protools_eudof_port() const = 0;

    // Derive `_EuDOF-<LocalHostName>._tcp` and Host_ID for reverse callback mDNS advertisement.
    virtual MdnsHostInfo detect_mdns_host_info() const = 0;

    // Register temporary reverse callback service via OS mDNS daemon (e.g. dns-sd on macOS).
    virtual std::unique_ptr<MdnsRegistration> register_mdns_service(
        const std::string& service_name,
        const std::string& service_type,
        uint16_t port,
        const std::string& host_mac_id,
        uint32_t orb_num) const = 0;

    // Standard per-user data directory for imported profiles, plugins, and config.
    virtual std::filesystem::path user_data_dir() const = 0;

    // Best-effort primary LAN IPv4 address for display in Web test UI (so phone OSC apps can connect).
    virtual std::string local_lan_ipv4() const = 0;

    // Monotonic clock in milliseconds.
    virtual int64_t monotonic_ms() const = 0;
};

std::unique_ptr<IPlatform> create_default_platform();

}  // namespace opendof::platform
