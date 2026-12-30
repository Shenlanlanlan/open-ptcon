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
    LinkedBank
};

struct DeviceViewConfig {
    std::string device_id;
    uint32_t bank_size{8};
    uint32_t bank_offset{0};
    uint64_t device_view_rev{1};
    DeviceFollowMode follow_mode{DeviceFollowMode::Independent};
    std::string bank_group;
    bool subscribe_meters{true};
    bool bank_link_pt{true};           // Bidirectional Bank Link PT (console bank <-> PT focus)
    int64_t meter_min_interval_ms{33};  // ~30 FPS default for phones/browsers (0 = uncapped)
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

    explicit SurfaceBridge(core::ICoreEngine& engine);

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

    void sync_device_upstream_subscriptions_locked(DeviceSlot& dev);
    std::optional<core::TrackKey> resolve_target_locked(DeviceSlot& dev, const BridgeAction& action);

    core::ICoreEngine& engine_;
    mutable std::mutex mu_;
    std::condition_variable egress_cv_;
    bool egress_dirty_{false};
    std::map<std::string, DeviceSlot> devices_;
    std::optional<core::TrackKey> selected_track_;
};

}  // namespace opendof::bridge
