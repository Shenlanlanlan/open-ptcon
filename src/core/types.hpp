#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace opendof::core {

// 5-state host lifecycle broadcast to all control surfaces and diagnostic UI.
enum class HostState {
    MissingEuconLib,
    WaitingProTools,
    NoSession,
    SessionLoadingOrReconnecting,
    Ready
};

inline const char* host_state_name(HostState s) {
    switch (s) {
        case HostState::MissingEuconLib: return "MISSING_EUCON_LIB";
        case HostState::WaitingProTools: return "WAITING_PRO_TOOLS";
        case HostState::NoSession: return "NO_SESSION";
        case HostState::SessionLoadingOrReconnecting: return "SESSION_LOADING_OR_RECONNECTING";
        case HostState::Ready: return "READY";
    }
    return "UNKNOWN";
}

// 4-layer orthogonal identity model (Codex M0 Decision 1).
struct IdentitySnapshot {
    std::string client_id;
    uint64_t conn_epoch{0};           // Incremented on TCP/callback reconnect (rotates our_node_id)
    uint64_t session_instance_id{0};  // Changed on new session / clone switch (even same GUID)
    uint64_t topology_rev{0};         // Incremented on in-session add/delete/reorder (0x0015/0x0004)
};

// Track immutable identity within a session instance.
struct TrackKey {
    uint32_t handle_id{0};
    uint32_t handle_gen{0};
    std::string guid;

    bool operator==(const TrackKey& o) const {
        return handle_id == o.handle_id && handle_gen == o.handle_gen && guid == o.guid;
    }
    bool operator<(const TrackKey& o) const {
        return std::tie(handle_id, handle_gen, guid) < std::tie(o.handle_id, o.handle_gen, o.guid);
    }
};

struct ControlHandle {
    uint32_t handle_id{0};
    uint32_t handle_gen{0};
    uint32_t node_type{0};
    uint32_t func_p23{0};
};

struct TrackSnapshot {
    uint32_t index{0};
    TrackKey key;
    std::string persistence_id;
    std::string name;
    std::string track_number;
    std::string track_type;
    std::string channel_format;
    std::string output_routing;
    std::string color_hex;
    std::map<uint32_t, ControlHandle> roles;   // 0x0067 PT role index -> handle
    std::map<uint32_t, ControlHandle> p23_map; // p23 function -> handle

    // Live host-confirmed values (Pro Tools is sole source of truth).
    float fader_norm{0.0f};
    std::string fader_text{"-inf dB"};
    float pan_norm{0.0f};
    bool mute{false};
    bool solo{false};
    bool selected{false};
    bool rec_arm{false};
    bool input_monitor{false};
    std::string automation_mode;
};

// Key for permanent meter assignments (Codex M0 Decision 1: excludes topology_rev!).
struct MeterKey {
    uint64_t conn_epoch{0};
    uint64_t session_instance_id{0};
    uint32_t track_hid{0};
    uint32_t track_gen{0};
    std::string track_guid;
    uint32_t meter_func{63};  // 63=Main, 73=GR, 111=PEC/Direct

    bool operator==(const MeterKey& o) const = default;
    bool operator<(const MeterKey& o) const {
        return std::tie(conn_epoch, session_instance_id, track_hid, track_gen, track_guid, meter_func) <
               std::tie(o.conn_epoch, o.session_instance_id, o.track_hid, o.track_gen, o.track_guid, o.meter_func);
    }
};

// Device-facing meter availability states (Codex M0 Decision 2).
enum class MeterAvailability {
    Unavailable,   // No GR plugin, remapping paused, unmapped, or disconnected
    SilenceFloor,  // Valid calibrated reading at silence floor (<= -143.9 dBFS)
    Available      // Valid live signal reading
};

inline const char* meter_availability_name(MeterAvailability a) {
    switch (a) {
        case MeterAvailability::Unavailable: return "UNAVAILABLE";
        case MeterAvailability::SilenceFloor: return "SILENCE_FLOOR";
        case MeterAvailability::Available: return "AVAILABLE";
    }
    return "UNAVAILABLE";
}

// Operation token attached to every write and revalidated at the last cancellable point (P0-3).
struct OperationToken {
    std::string client_id;
    uint64_t conn_epoch{0};
    uint64_t session_instance_id{0};
    uint64_t topology_rev{0};
    bool require_exact_topology_rev{false};  // True for index/routing/plugin steps sensitive to topology change
    TrackKey track;
    uint32_t target_hid{0};                  // Resolved sub-target handle (plugin/routing/control)
    uint32_t target_gen{0};
    uint32_t control_slot{0};
};

struct TokenCheckResult {
    bool valid{false};
    std::string reason;
};

// 4-state write lifecycle (Codex M0 Decision 3).
enum class WriteLifecycleState {
    Queued,
    InFlightWire,
    HostConfirmed,
    OutcomeUnknown,
    AbortedClean,
    AbortedPartialNeedsReconcile
};

inline const char* write_state_name(WriteLifecycleState s) {
    switch (s) {
        case WriteLifecycleState::Queued: return "QUEUED";
        case WriteLifecycleState::InFlightWire: return "IN_FLIGHT_WIRE";
        case WriteLifecycleState::HostConfirmed: return "HOST_CONFIRMED";
        case WriteLifecycleState::OutcomeUnknown: return "OUTCOME_UNKNOWN";
        case WriteLifecycleState::AbortedClean: return "ABORTED_CLEAN";
        case WriteLifecycleState::AbortedPartialNeedsReconcile: return "ABORTED_PARTIAL_NEEDS_RECONCILE";
    }
    return "UNKNOWN";
}

// Non-idempotent operations MUST NEVER be blindly replayed on OutcomeUnknown.
enum class WriteIdempotency {
    IdempotentCoalescable,  // Continuous fader / pan within same gesture
    NonIdempotent           // Toggle, RelativeDelta, Record, Plugin mount/unmount, Routing confirm
};

struct TouchLease {
    std::string owner_device_id;
    uint64_t gesture_id{0};
    OperationToken token;
    int64_t last_activity_ms{0};
    bool capacitive{true};
    bool active{false};
};

// Advanced EUCON core feature data models (Commands, AAX Plugins, Sends/I/O, Automation Mode).
struct CommandInfo {
    std::string path;
    uint32_t handle_id{0};
    uint32_t handle_gen{0};
    uint32_t node_type{0};
};

struct PluginParamInfo {
    uint32_t index{0};
    std::string name;
    std::vector<std::string> short_names;
    uint32_t handle_id{0};
    uint32_t handle_gen{0};
    uint32_t tsil_id{0};
    std::string vt_guid;
    uint32_t max_val{0};
    std::vector<std::string> choices;
    std::string display;
    std::string short_display;
    float fval{0.0f};
    uint32_t raw_int{0};
    bool has_value{false};
};

struct PluginSlotInfo {
    uint32_t slot_index{0};
    char slot_letter{'A'};
    std::string plugin_name;
    bool inactive{false};
    std::string aax_fourcc;
    uint32_t slot_handle_id{0};
    uint32_t slot_handle_gen{0};
};

struct PluginCatalogInfo {
    std::vector<std::string> top_items;
    std::string branch;
    std::vector<std::string> categories;
    std::string matched_category;
    std::vector<std::string> plugins;
};

struct PluginActionResult {
    bool ok{false};
    std::string status;
    std::string detail;
    std::string plugin_name;
    std::string before_display;
    std::string after_display;
    std::optional<bool> bypassed_protocol;
};

struct SendSlotInfo {
    uint32_t slot_index{0};
    char slot_letter{'A'};
    std::string label;
    std::string destination;
    uint32_t level_handle_id{0};
    uint32_t level_handle_gen{0};
    uint32_t tsil_id{0};
};

struct IoAssignOptions {
    std::vector<std::string> physical;
    std::vector<std::string> buses;
};

struct RouteAssignResult {
    bool ok{false};
    std::string status;
    std::string category;
    std::optional<SendSlotInfo> after_send;
    bool recovered_after_timeout{false};
};

struct AutoModeResult {
    bool ok{false};
    std::string status;
    int readback_index{-1};
    std::string readback_label;
};

}  // namespace opendof::core
