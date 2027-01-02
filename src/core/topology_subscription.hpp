#pragma once

#include "core/metrics.hpp"
#include "core/slot_allocator.hpp"
#include "core/types.hpp"

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace opendof::core {

enum class PersistentSlotState {
    Unbound,
    ActiveVisible,
    ActiveHidden,           // 0x0014 retained, 0x006F OFF
    QuarantinedClosing,     // In-session deleted/mutated track: muted in dispatcher, closing on same session
    QuarantinedStaleSession,// Cross-session switch: muted in dispatcher, NEVER released on new session!
    Closed
};

enum class StripSlotKind {
    Fader,      // p23=6 (Volume fader prim=0 + Mute LED)
    Solo,       // p23=9 (Solo LED)
    Select,     // p23=10 (Select LED)
    RecordLed,  // p23=12 (Record Arm LED)
    InputMonitor// p23=7 / role=15 (Input Monitor LED)
};

struct PersistentStripSlot {
    TrackKey track;
    uint64_t conn_epoch{0};
    uint64_t session_instance_id{0};
    uint64_t slot_gen{1};
    uint32_t local_proc_id{0};
    uint32_t local_proc_gen{1};
    uint32_t fader_local_slot{0};
    uint32_t solo_local_slot{0};
    uint32_t select_local_slot{0};
    uint32_t rec_local_slot{0};
    uint32_t input_mon_local_slot{0};
    PersistentSlotState state{PersistentSlotState::Unbound};
    std::set<std::string> consumers;  // Shared upstream consumer IDs (e.g. "deviceA", "deviceB")
};

enum class TopologyChangeKind {
    Unchanged,
    InSessionEdit,   // Add / delete / reorder inside same session_instance_id -> topology_rev++
    SessionSwitch    // New session or same-GUID clone -> session_instance_id++ & reconnect required!
};

struct TopologyDiffResult {
    TopologyChangeKind kind{TopologyChangeKind::Unchanged};
    uint64_t new_session_instance_id{0};
    uint64_t new_topology_rev{0};
    std::vector<TrackKey> retained_tracks;
    std::vector<PersistentStripSlot> slots_to_close_same_session;  // ONLY populated for InSessionEdit!
    std::vector<PersistentStripSlot> stale_session_quarantined;    // NEVER send release on new session!
    bool reconnect_required{false};
};

struct CallbackDispatchDecision {
    bool forward_to_bridge{false};
    bool reconnect_required{false};
    std::optional<TrackKey> track;
    StripSlotKind slot_kind{StripSlotKind::Fader};
    uint64_t slot_gen{0};
    std::string reason;
};

struct TouchReleaseDecision {
    bool send_wire_touch_off{false};
    bool host_reconcile_needed{false};
    bool reconnect_required{false};
    OperationToken token;
    std::string reason;
};

// P0-1 + P0-3 State Coordinator:
// - Maintains the 4-layer identity model (conn_epoch, session_instance_id, topology_rev).
// - Distinguishes in-session track edit vs session switch (including same-GUID clones).
// - Manages shared upstream persistent strip subscriptions, consumer refcounting, and slot quarantine.
// - Tracks touch leases and validates OperationTokens atomically.
class TopologyAndSubscriptionManager {
public:
    TopologyAndSubscriptionManager(SlotAllocator& allocator, MetricsCollector& metrics, std::string client_id);

    // Epoch lifecycle (called on connect/reconnect).
    void begin_new_connection_epoch(uint64_t conn_epoch, uint64_t session_instance_id);

    // Called when inbound 0x0015 / 0x0004 signals topology rebuild.
    void mark_topology_dirty();
    bool is_topology_dirty() const;

    // Apply freshly enumerated track snapshot + optional session root handle (hid, gen) + optional 0x000A session signature.
    // NOTE: session root stability is treated conservatively: if session signature or root shifts OR all prior tracks shift (hid, gen),
    // it is classified as SessionSwitch!
    TopologyDiffResult apply_track_enumeration(
        const std::vector<TrackSnapshot>& new_tracks,
        std::optional<std::pair<uint32_t, uint32_t>> session_root_hg = std::nullopt,
        const std::string& session_signature = "");

    // Register/acquire shared upstream strip subscription for consumer_id.
    // Returns existing slot when already bound (zero duplicate 0x0014!).
    std::optional<PersistentStripSlot> acquire_strip_consumer(
        const TrackKey& track, const std::string& consumer_id, bool& need_wire_0014_out, bool& need_wire_006f_on_out);

    // Release a consumer; only signals need_wire_006f_off_out when last consumer detaches.
    bool release_strip_consumer(const TrackKey& track, const std::string& consumer_id,
                                uint32_t& local_proc_id_out, bool& need_wire_006f_off_out);

    // Mark a QuarantinedClosing slot finished closing on the same session (or escalate on error).
    void confirm_quarantined_slot_closed(uint32_t fader_slot, bool off_ok);

    // Register known meter/aux local slots so benign Pro Tools 0x0046 callbacks
    // are recognized (muted safely) instead of falsely triggering unknown-slot reconnect escalation!
    void register_known_meter_slot(uint32_t local_slot);
    void register_known_aux_range(uint32_t base_slot, uint32_t count);

    // Inbound 0x0046 callback gating (P0-1 core invariant: quarantined/unknown slots NEVER forward!).
    CallbackDispatchDecision evaluate_inbound_slot_callback(uint32_t slot);

    // Atomic P0-3 OperationToken validation (called at last cancellable point by OrderedSendQueue!).
    TokenCheckResult validate_token(const OperationToken& token) const;
    OperationToken issue_token(const TrackKey& track, uint32_t target_hid = 0, uint32_t target_gen = 0,
                               uint32_t control_slot = 0, bool require_exact_topology_rev = false) const;

    // Touch lease ownership (Codex M0 Decision 1 & 3).
    bool begin_touch(const std::string& device_id, uint64_t gesture_id, const TrackKey& track,
                     bool capacitive, int64_t now_ms, TouchLease& out_lease);
    bool has_active_touch_by(const std::string& device_id, const TrackKey& track) const;
    void refresh_touch_activity(const std::string& device_id, const TrackKey& track, int64_t now_ms);
    bool can_device_write_fader(const std::string& device_id, const TrackKey& track, uint64_t gesture_id) const;
    TouchReleaseDecision end_touch(const std::string& device_id, uint64_t gesture_id, const TrackKey& track);
    std::vector<TouchReleaseDecision> expire_non_capacitive_touches(int64_t now_ms, int64_t timeout_ms);
    std::vector<TouchReleaseDecision> handle_device_disconnected(const std::string& device_id);
    std::vector<TouchReleaseDecision> handle_host_disconnected();

    IdentitySnapshot identity() const;
    std::vector<TrackSnapshot> tracks_snapshot() const;
    std::optional<TrackSnapshot> find_track_by_key(const TrackKey& key) const;
    void update_track_live_fader(const TrackKey& key, float norm, const std::string& text);
    void update_track_live_switch(const TrackKey& key, const std::string& sw_name, bool on);
    void update_track_live_auto_mode(const TrackKey& key, const std::string& mode_label);
    std::optional<TrackKey> update_track_live_color(uint32_t track_hid, const std::string& color_hex);
    std::vector<PersistentStripSlot> active_slots_snapshot() const;
    size_t active_slot_count() const;
    size_t quarantined_slot_count() const;
    size_t active_touch_count() const;
    bool reconnect_escalation_pending() const;

private:
    bool is_track_alive_locked(const TrackKey& key) const;
    void invalidate_touches_for_deleted_tracks_locked(bool is_session_switch);

    SlotAllocator& allocator_;
    MetricsCollector& metrics_;
    mutable std::mutex mu_;

    IdentitySnapshot id_;
    bool topology_dirty_{false};
    bool reconnect_escalation_{false};
    uint64_t next_slot_gen_{1};
    std::optional<std::pair<uint32_t, uint32_t>> last_session_root_hg_;
    std::string last_session_sig_;
    std::vector<TrackSnapshot> current_tracks_;
    std::map<TrackKey, PersistentStripSlot> active_by_track_;
    std::map<uint32_t, std::pair<TrackKey, StripSlotKind>> active_slot_to_track_;
    std::set<uint32_t> known_meter_slots_;
    std::map<uint32_t, PersistentStripSlot> quarantined_by_slot_;
    std::map<TrackKey, TouchLease> active_touches_;  // 1 active owner per track at a time
};

}  // namespace opendof::core
