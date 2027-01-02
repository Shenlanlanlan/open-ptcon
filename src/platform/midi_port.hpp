#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace opendof::platform {

struct MidiPortInfo {
    std::string name;
    bool is_input{false};
    bool is_output{false};
    bool is_virtual{false};
};

// Zero-dependency OS MIDI transport abstraction (CoreMIDI on macOS, WinMM on Windows, Mock in CTest).
class IMidiBackend {
public:
    using MidiBytesCb = std::function<void(const std::string& port_name, const uint8_t* data, size_t len)>;
    using TopologyChangedCb = std::function<void()>;

    virtual ~IMidiBackend() = default;

    virtual bool start(MidiBytesCb on_rx, TopologyChangedCb on_topology_changed = nullptr) = 0;
    virtual void stop() = 0;

    virtual std::vector<MidiPortInfo> list_ports() const = 0;

    // Connect to an existing OS MIDI input/output port pair matching `port_name`.
    virtual bool open_port_pair(const std::string& port_name) = 0;
    virtual void close_port_pair(const std::string& port_name) = 0;

    // Create a host-owned virtual MIDI endpoint pair (macOS CoreMIDI) so virtual MCU testers or apps
    // (TouchOSC / virtual UF8) can connect directly without physical hardware or IAC setup!
    virtual bool create_virtual_port(const std::string& port_name) = 0;

    virtual bool send_bytes(const std::string& port_name, const uint8_t* data, size_t len) = 0;

    bool send_short(const std::string& port_name, uint8_t b0, uint8_t b1, uint8_t b2) {
        const uint8_t buf[3] = {b0, b1, b2};
        return send_bytes(port_name, buf, 3);
    }
    bool send_short2(const std::string& port_name, uint8_t b0, uint8_t b1) {
        const uint8_t buf[2] = {b0, b1};
        return send_bytes(port_name, buf, 2);
    }
};

std::unique_ptr<IMidiBackend> create_default_midi_backend();

}  // namespace opendof::platform
