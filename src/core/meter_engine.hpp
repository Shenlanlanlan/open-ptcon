#pragma once

#include "core/metrics.hpp"
#include "core/slot_allocator.hpp"
#include "core/types.hpp"
#include "core/wire.hpp"

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace opendof::core {

enum class UdpEndpointState {
    Unbound,
    BoundFixed,
    MigrateUnsub0087,
    MigrateWaitMapRemoved,
    MigrateSetNewAddr0013,
    MigrateResub0087,
    MigrateWaitNewMap
};

// Orthogonal meter states (Codex M0 Decision 2):
// 0x0014 assignment, 0x006F visibility, 0x0087 subscription, 0x008D mapping, and live availability are separate!
enum class MeterMapState {
    Unmapped,
    RemappingPaused,  // Anti-flash guard: reports UNAVAILABLE until post-remap quiet/fresh monotonic frame passes!
    MappedActive
};

struct MeterSamplePoint {
    uint64_t local_map_gen{0};
    uint32_t frame{0};
    uint32_t seq{0};
    float primary_db{-144.0f};
    int64_t recv_mono_ms{0};
};

struct MeterAssignmentRecord {
    MeterKey key;  // Excludes topology_rev! Survives in-session edits!
    uint32_t local_proc_id{0};
    uint32_t local_slot_id{0};
    uint32_t meter_id{0};
    uint32_t meter_gen{0};

    bool subscribed_0087{false};
    bool strip_visible_006f{false};  // Allowed to be false while subscribed_0087 == true!

    MeterMapState map_state{MeterMapState::Unmapped};
    uint64_t local_map_gen{0};
    int32_t bucket{-1};
    uint16_t slot_index{0};
    uint32_t format_raw{0};
    int64_t remap_unpause_after_ms{0};
    uint64_t remap_min_packets_to_skip{0};
    uint64_t remap_seen_packets{0};

    bool has_last_order{false};
    uint32_t last_frame{0};
    uint32_t last_seq{0};

    MeterAvailability availability{MeterAvailability::Unavailable};
    float latest_db{-144.0f};

    // Uncapped live counter separated from bounded 256-sample ring buffer (P0-2 / P1-2).
    uint64_t total_valid_updates{0};
    uint64_t dropped_stale_remap_packets{0};
    uint64_t dropped_duplicate_packets{0};
    uint64_t dropped_out_of_order_packets{0};
    std::deque<MeterSamplePoint> ring_256;
};

struct RequestedMeterTarget {
    std::string track_guid;
    uint32_t meter_func{63};  // 63=Main, 73=GR
    std::optional<float> expected_db;
    float tolerance_db{0.2f};
};

struct MeterValidationReport {
    bool ok{false};
    bool mapped_ok{false};
    bool valid_updates_ok{false};
    bool calibrated_ok{false};
    std::vector<std::string> errors;
    size_t matched_targets{0};
    size_t requested_targets{0};
};

// P0-2 + P1-1 + P1-2 Fixed-Endpoint & Reused-Assignment Meter Engine.
class MeterEngine {
public:
    static constexpr size_t kRingCapacity = 256;

    MeterEngine(SlotAllocator& allocator, MetricsCollector& metrics);

    // Bind fixed UDP port once per conn_epoch.
    bool bind_fixed_udp_port(uint64_t conn_epoch, uint16_t udp_port);
    void reset_for_new_epoch(uint64_t conn_epoch);

    // Strict 5-step endpoint migration state machine (fails safely on out-of-order calls).
    bool begin_endpoint_migration(uint16_t target_new_port);
    bool on_migration_map_removed();
    bool on_migration_addr_updated();
    bool on_migration_resubscribed();
    bool on_migration_new_map_confirmed();

    // Assign or reuse permanent 0x0014 meter record by MeterKey (WITHOUT topology_rev!).
    // If already cached for (conn_epoch, session_instance_id, track_hid, track_gen, guid, func), reuses with ZERO new slots!
    bool ensure_assignment(const MeterKey& key,
                           const std::function<wire::AssignResult0014(uint32_t loc_proc, uint32_t loc_slot)>& wire_assign_fn,
                           MeterAssignmentRecord& out_rec,
                           bool& newly_assigned_out);

    // Orthogonal controls: visibility (0x006F) vs subscription (0x0087).
    void set_strip_visibility(const MeterKey& key, bool visible);
    void set_subscribed_0087(const MeterKey& key, bool subscribed);

    // Apply inbound 0x008D delta: handles removals, 0xFFFFFFFF invalidation, and slot remaps with anti-flash pause!
    void apply_008d_delta(const wire::MeterDelta008D& delta, int64_t now_ms, int64_t remap_guard_ms = 60);

    // Ingest raw EUBM UDP datagram with strict validation, frame-order check, pre-enqueue map_gen filter, and remap guard!
    bool ingest_eubm_datagram(const uint8_t* data, size_t len,
                              std::optional<uint32_t> expected_node_id,
                              int64_t now_ms);

    // P1-1 strict per-(guid, func) validation: rejects duplicate roles, missing roles, zero packets, non-finite, out-of-tolerance!
    MeterValidationReport validate_targets(
        uint64_t conn_epoch,
        uint64_t session_instance_id,
        const std::vector<RequestedMeterTarget>& requested,
        const std::vector<std::pair<std::string, uint32_t>>& returned_guid_funcs) const;

    std::optional<MeterAssignmentRecord> get_record(const MeterKey& key) const;
    UdpEndpointState endpoint_state() const;
    uint16_t bound_udp_port() const;
    size_t assignment_count() const;
    uint64_t packets_invalid() const;

private:
    SlotAllocator& allocator_;
    MetricsCollector& metrics_;
    mutable std::mutex mu_;

    uint64_t conn_epoch_{0};
    UdpEndpointState ep_state_{UdpEndpointState::Unbound};
    uint16_t udp_port_{0};
    uint16_t pending_new_port_{0};
    uint64_t global_map_gen_{0};
    uint64_t packets_invalid_{0};

    std::map<MeterKey, MeterAssignmentRecord> by_key_;
    std::map<std::pair<uint32_t, uint32_t>, MeterKey> by_meter_handle_;  // (meter_id, meter_gen) -> MeterKey
    std::map<std::pair<int32_t, uint16_t>, MeterKey> by_bucket_slot_;    // (bucket, slot_index) -> MeterKey
    std::map<std::pair<int32_t, uint16_t>, std::pair<uint32_t, uint32_t>> slot_last_wire_order_;
};

}  // namespace opendof::core
