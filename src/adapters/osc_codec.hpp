#pragma once

#include "bridge/actions.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace opendof::adapters {

using OscArg = std::variant<int32_t, float, std::string>;

struct OscMessage {
    std::string address;
    std::vector<OscArg> args;
};

// Pure OSC 1.0 binary encoder & decoder (4-byte aligned, big-endian, zero external deps).
std::vector<uint8_t> encode_osc(const OscMessage& msg);
std::optional<OscMessage> decode_osc(const uint8_t* data, size_t len);

// JSON representation `{ "addr": "/...", "args": [...] }` shared by WebSocket virtual OSC mixer.
std::string osc_to_json(const OscMessage& msg);
std::optional<OscMessage> json_to_osc(const std::string& json);

// Default OSC address table <-> internal BridgeAction translation.
std::optional<bridge::BridgeAction> osc_to_bridge_action(
    const OscMessage& msg, const std::string& device_id, uint64_t gesture_id = 0);
std::vector<OscMessage> bridge_action_to_osc(const bridge::BridgeAction& action);

}  // namespace opendof::adapters
