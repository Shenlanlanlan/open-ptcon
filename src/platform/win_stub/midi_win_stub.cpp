#include "platform/midi_port.hpp"

namespace opendof::platform {
namespace {

class WinStubMidiBackend final : public IMidiBackend {
public:
    bool start(MidiBytesCb, TopologyChangedCb) override { return true; }
    void stop() override {}
    std::vector<MidiPortInfo> list_ports() const override { return {}; }
    bool open_port_pair(const std::string&) override { return false; }
    void close_port_pair(const std::string&) override {}
    bool create_virtual_port(const std::string&) override { return false; }
    bool send_bytes(const std::string&, const uint8_t*, size_t) override { return false; }
};

}  // namespace

std::unique_ptr<IMidiBackend> create_default_midi_backend() {
    return std::make_unique<WinStubMidiBackend>();
}

}  // namespace opendof::platform
