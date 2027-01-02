#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace opendof::bridge {

// Explicit internal operation kinds (Codex M0 Section 4 — never conflate SetValue/Toggle/Delta/Momentary!).
enum class ActionOpKind {
    SetValue,
    Toggle,
    RelativeDelta,
    Momentary,
    StateNotify
};

// Target addressing (NOT hardcoded to 8 strips or mono meters!).
enum class TargetMode {
    BankSlot,       // Device-relative strip index (0..N-1) resolved via device's BankView
    TrackUid,       // Direct track GUID/key
    SelectedTrack,  // Follow current selected track
    AttentionTrack, // Follow Attention track (Node attr 0x4D)
    LockedTrack,    // Locked to specific track regardless of bank/selection
    GlobalTransport,
    BridgeSystem
};

enum class ActionSource {
    DeviceInput,
    HostFeedback
};

enum class ControlParam {
    None,
    Fader,
    FaderTouch,
    Pan,
    Pan3D,       // Multi-axis gesture (x, y, z, optional div, lfe)
    PanParamNotify,
    DawFocusNotify,
    TracksUpdatedNotify,
    DeviceIdentityNotify,
    Mute,
    Solo,
    Select,
    RecordArm,
    InputMonitor,
    TrackColor,
    SetAttention,
    AutomationMode,
    PluginBypass,
    PluginWindow,
    PluginParamDelta,
    SendLevelDelta,
    GlobalCommand,
    MeterMain,
    MeterGR,
    BankPrev,
    BankNext,
    NudgePrev,
    NudgeNext,
    BankOffset,
    BankLinkPt,
    TransportPlay,
    TransportStop,
    TransportRecord,
    TransportLoop,
    RequestSync,
    HostState
};

struct AxisValue {
    std::string axis;  // e.g. "v", "x", "y", "z", "div", "lfe"
    float value{0.0f};
    bool available{true};
};

struct BridgeAction {
    std::string device_id;
    uint64_t gesture_id{0};
    ActionSource source{ActionSource::DeviceInput};
    ActionOpKind op_kind{ActionOpKind::SetValue};
    TargetMode target_mode{TargetMode::BankSlot};
    uint32_t bank_slot_index{0};  // 0-based strip index on device
    core::TrackKey locked_track;
    ControlParam param{ControlParam::None};
    std::vector<AxisValue> axes;
    bool bool_val{false};
    int32_t int_val{0};
    uint32_t sub_slot_index{0};
    std::string text_val;
    std::string extra_text;
    core::MeterAvailability meter_avail{core::MeterAvailability::Unavailable};
    bool capacitive_touch{true};
    int64_t timestamp_ms{0};
};

}  // namespace opendof::bridge
