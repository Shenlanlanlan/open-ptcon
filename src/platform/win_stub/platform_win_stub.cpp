#include "platform/platform.hpp"

#include <chrono>

namespace opendof::platform {
namespace {

// Windows portability stub (M5 implementation target).
class WinStubPlatform final : public IPlatform {
public:
    bool is_eucon_runtime_installed() const override { return false; }
    std::string eucon_runtime_expected_path() const override { return "C:\\Program Files\\Avid\\EuControl\\EuCon2.dll"; }
    EuconPeerStatus detect_eucon_peers() const override { return {}; }
    std::optional<uint16_t> find_protools_eudof_port() const override { return std::nullopt; }
    MdnsHostInfo detect_mdns_host_info() const override { return {"_EuDOF-Windows._tcp", "00-00-00-00-00-00"}; }
    std::unique_ptr<MdnsRegistration> register_mdns_service(
        const std::string&, const std::string&, uint16_t, const std::string&, uint32_t) const override {
        return nullptr;
    }
    std::filesystem::path user_data_dir() const override { return std::filesystem::current_path() / "opendof-bridge-data"; }
    std::string local_lan_ipv4() const override { return "127.0.0.1"; }
    int64_t monotonic_ms() const override {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }
};

}  // namespace

std::unique_ptr<IPlatform> create_default_platform() {
    return std::make_unique<WinStubPlatform>();
}

}  // namespace opendof::platform
