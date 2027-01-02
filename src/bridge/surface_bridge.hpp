#pragma once

#include "bridge/actions.hpp"
#include "core/engine.hpp"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace opendof::bridge {

enum class DeviceFollowMode {
    Independent,
    FollowSelected,
    LinkedBank,
    Mirror,
    LinkS1
};

inline std::string follow_mode_name(DeviceFollowMode m) {
    switch (m) {
        case DeviceFollowMode::Independent: return "independent";
        case DeviceFollowMode::FollowSelected: return "follow";
        case DeviceFollowMode::LinkedBank: return "linked";
        case DeviceFollowMode::Mirror: return "mirror";
        case DeviceFollowMode::LinkS1: return "link_s1";
    }
    return "independent";
}

inline DeviceFollowMode parse_follow_mode(const std::string& s) {
    if (s == "follow" || s == "follow_selected" || s == "FollowSelected") return DeviceFollowMode::FollowSelected;
    if (s == "linked" || s == "linked_bank" || s == "LinkedBank" || s == "gang") return DeviceFollowMode::LinkedBank;
    if (s == "mirror" || s == "Mirror") return DeviceFollowMode::Mirror;
    if (s == "link_s1" || s == "LinkS1" || s == "s1") return DeviceFollowMode::LinkS1;
    return DeviceFollowMode::Independent;
}

struct DeviceViewConfig {
    std::string device_id;
    uint32_t bank_size{8};
    uint32_t bank_offset{0};
    uint64_t device_view_rev{1};
    DeviceFollowMode follow_mode{DeviceFollowMode::Independent};
    std::string bank_group{"main"};
    bool subscribe_meters{true};
    bool bank_link_pt{true};           // Bidirectional Bank Link PT (console bank <-> PT focus)
    int64_t meter_min_interval_ms{33};  // ~30 FPS default for phones/browsers (0 = uncapped)
    std::string profile_id{"default_osc"};
    std::string transport{"osc_udp"};
    int32_t group_order{0};
    int32_t s1_track_offset{8};         // Offset relative to Avid S1 leftmost track in LinkS1 mode (+8 = right of 1x S1, 0 = mirror S1)
};

struct DeviceConfigPatch {
    std::optional<std::string> profile_id;
    std::optional<DeviceFollowMode> follow_mode;
    std::optional<std::string> bank_group;
    std::optional<int32_t> group_order;
    std::optional<int32_t> s1_track_offset;
    std::optional<uint32_t> bank_size;
    std::optional<uint32_t> bank_offset;
    std::optional<bool> bank_link_pt;
    std::optional<int64_t> meter_min_interval_ms;
};

struct DeviceStatusSnapshot {
    DeviceViewConfig cfg;
    uint64_t dropped_backpressure{0};
    size_t active_gestures{0};
};

// Non-blocking per-device egress buffer:
// Continuous streams (fader/pan/meter) overwrite latest slot ("drop-old-keep-latest") so slow Wi-Fi
// or background tabs NEVER block eudof-core!
class DropOldEgressBuffer {
public:
    void push_continuous(const std::string& slot_key, BridgeAction action);
    void push_reliable(BridgeAction action);
    std::vector<BridgeAction> drain(size_t max_items = 128);
    uint64_t dropped_overwritten_count() const;

private:
    mutable std::mutex mu_;
    std::map<std::string, BridgeAction> continuous_latest_;
    std::vector<BridgeAction> reliable_queue_;
    uint64_t dropped_overwritten_{0};
};

// SurfaceBridge:
// - Owns each device's view (Bank offset, Follow mode, gesture target lock) and control arbitration.
// - Aggregates upstream strip subscriptions across all devices (shared upstream, banking B does NOT disrupt A!).
// - Prevents echo loops (DeviceInput vs HostFeedback + active touch guard).
// - Reconciles desired device views after reconnect / topology change and pushes fresh snapshots.
class SurfaceBridge {
public:
    using DeviceSendFn = std::function<void(const BridgeAction&)>;
    using DevicesChangedCb = std::function<void(size_t)>;
    using GlobalEventCb = std::function<void(const BridgeAction&)>;

    explicit SurfaceBridge(core::ICoreEngine& engine);

    void set_devices_changed_callback(DevicesChangedCb cb);
    void set_global_event_callback(GlobalEventCb cb);

    void register_device(const DeviceViewConfig& cfg, DeviceSendFn send_fn);
    void unregister_device(const std::string& device_id);

    // Handle an incoming action from any adapter (OSC UDP, WebSocket, future hardware).
    bool handle_device_action(const BridgeAction& action);

    // Push a complete bank & host-state snapshot to one device (e.g. on connect, bank switch, or /sync).
    void send_full_snapshot(const std::string& device_id);

    // Handle host feedback from eudof-core.
    void on_host_feedback(const core::HostFeedbackEvent& ev);

    // Flush non-blocking egress buffers for all registered devices.
    void flush_egress();
    // Event-driven wait: wakes immediately (sub-ms) when new feedback arrives, or after max_wait_ms.
    void wait_and_flush_egress(int max_wait_ms);
    void wake_egress();

    DeviceViewConfig get_device_view(const std::string& device_id) const;
    std::string get_device_profile(const std::string& device_id) const;
    bool update_device_config(const std::string& device_id, const DeviceConfigPatch& patch);
    std::vector<DeviceStatusSnapshot> list_devices() const;
    size_t device_count() const;
    uint64_t total_dropped_backpressure() const;

private:
    struct DeviceSlot {
        DeviceViewConfig cfg;
        DeviceSendFn send_fn;
        std::vector<core::TrackKey> current_strip_tracks;
        // Active gesture lock: device holds original TrackKey throughout touch even if bank/topology shifts!
        std::map<uint64_t, core::TrackKey> gesture_locked_tracks;
        std::map<std::string, int64_t> last_meter_push_ms;
        DropOldEgressBuffer egress;
    };

    void sync_device_upstream_subscriptions_locked(DeviceSlot& dev, bool allow_bank_clamp = true);
    std::vector<std::string> apply_linked_group_layout_locked(const std::string& group, uint32_t base_offset);
    std::vector<std::string> apply_link_s1_layout_locked(int32_t s1_leftmost_idx);
    std::vector<std::string> sync_follow_selected_devices_locked(uint32_t target_track_idx);
    int32_t last_s1_leftmost_idx_{0};
    uint64_t last_seen_conn_epoch_{0};
    std::optional<core::TrackKey> resolve_target_locked(DeviceSlot& dev, const BridgeAction& action);

    core::ICoreEngine& engine_;
    mutable std::mutex mu_;
    std::condition_variable egress_cv_;
    bool egress_dirty_{false};
    std::map<std::string, DeviceSlot> devices_;
    std::map<std::string, DeviceViewConfig> saved_configs_;
    std::optional<core::TrackKey> selected_track_;
    std::optional<core::TrackKey> attention_track_;
    DevicesChangedCb devices_changed_cb_;
    GlobalEventCb global_event_cb_;
    void notify_devices_changed(size_t count);
    void emit_global_event(const BridgeAction& act);
};

}  // namespace opendof::bridge
