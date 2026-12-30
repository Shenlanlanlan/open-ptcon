#include "core/meter_engine.hpp"
#include "core/metrics.hpp"
#include "core/slot_allocator.hpp"
#include "core/wire.hpp"
#include "test_harness.hpp"

#include <limits>
#include <vector>

using namespace opendof::core;

namespace {

std::vector<uint8_t> make_eubm_single(uint8_t bucket, uint32_t nid, uint16_t slot,
                                      uint32_t seq, uint32_t frame, float val_db, uint8_t flag = 1) {
    std::vector<uint8_t> pkt = {'E', 'U', 'B', 'M', 1, bucket, 0, 0};
    wire::append_u32_le(pkt, nid);
    wire::append_u16_le(pkt, slot);
    wire::append_u16_le(pkt, slot);
    wire::append_u32_le(pkt, seq);
    wire::append_u32_le(pkt, frame);
    wire::append_f32_le(pkt, val_db);
    pkt.push_back(flag);
    return pkt;
}

}  // namespace

int main() {
    SlotAllocator alloc;
    MetricsCollector metrics;
    MeterEngine meters(alloc, metrics);

    // 1. Fixed UDP endpoint per conn_epoch (rejects silent hot-swap; allows strict 5-step migration)
    EXPECT_TRUE(meters.bind_fixed_udp_port(1, 59100));
    EXPECT_TRUE(!meters.bind_fixed_udp_port(1, 59200));  // Hot-swap rejected!
    EXPECT_TRUE(meters.begin_endpoint_migration(59200));
    EXPECT_TRUE(meters.on_migration_map_removed());
    EXPECT_TRUE(meters.on_migration_addr_updated());
    EXPECT_TRUE(meters.on_migration_resubscribed());
    EXPECT_TRUE(meters.on_migration_new_map_confirmed());
    EXPECT_EQ(meters.bound_udp_port(), 59200u);

    // 2. P0-2: 64 tracks x 2 functions (Main=63, GR=73) across 220 rounds -> ZERO slot growth after warmup!
    uint32_t next_mid = 1000;
    for (int round = 0; round < 220; ++round) {
        for (uint32_t tr = 0; tr < 64; ++tr) {
            for (uint32_t fn : {63u, 73u}) {
                MeterKey mk{1, 1, 100 + tr, 1, "{TR-" + std::to_string(tr) + "}", fn};
                MeterAssignmentRecord rec;
                bool newly = false;
                bool ok = meters.ensure_assignment(
                    mk,
                    [&](uint32_t, uint32_t) {
                        wire::AssignResult0014 r;
                        r.ok = true;
                        r.function_id = static_cast<int32_t>(fn);
                        r.meter_id = next_mid++;
                        r.meter_gen = 1;
                        return r;
                    },
                    rec, newly);
                EXPECT_TRUE(ok);
                if (round == 0) EXPECT_TRUE(newly);
                else EXPECT_TRUE(!newly);
            }
        }
        if (round == 0) {
            EXPECT_EQ(alloc.reserved_count(), 64u * 2u * 4u);  // 2 proc + 2 slot per assignment = 512 slots fixed!
        } else {
            EXPECT_EQ(alloc.reserved_count(), 64u * 2u * 4u);  // Strictly flat across all 220 rounds!
        }
    }

    // 3. Orthogonal 0x006F visibility vs 0x0087 subscription: hidden track continues receiving valid meters!
    MeterKey loud_key{1, 1, 100, 1, "{TR-0}", 63};
    MeterKey quiet_key{1, 1, 101, 1, "{TR-1}", 63};
    auto loud_rec = meters.get_record(loud_key);
    auto quiet_rec = meters.get_record(quiet_key);
    EXPECT_TRUE(loud_rec.has_value() && quiet_rec.has_value());

    meters.set_subscribed_0087(loud_key, true);
    meters.set_strip_visibility(loud_key, false);  // Hidden on 0x006F, still subscribed on 0x0087!

    const uint32_t mono_fmt = (1u << 27) | 1u;
    wire::MeterDelta008D d_loud;
    d_loud.added.push_back({loud_rec->meter_id, loud_rec->meter_gen, 0, 0, mono_fmt, 0, 1, 1, 0});
    meters.apply_008d_delta(d_loud, 1000, 60);

    // Push 300 frames (> 256 ring capacity!) on loud track at -12.0 dBFS -> ring stays 256, total_valid_updates == 300!
    for (uint32_t f = 1; f <= 300; ++f) {
        auto pkt = make_eubm_single(0, 77, 0, f, f, -12.0f);
        EXPECT_TRUE(meters.ingest_eubm_datagram(pkt.data(), pkt.size(), 77, 1000 + f));
    }
    auto after_300 = meters.get_record(loud_key);
    EXPECT_EQ(after_300->total_valid_updates, 300u);
    EXPECT_EQ(after_300->ring_256.size(), 256u);
    EXPECT_TRUE(after_300->availability == MeterAvailability::Available);
    EXPECT_NEAR(after_300->latest_db, -12.0f, 1e-3);

    // 4. Codex M0 Product Acceptance Scenario + P1-2:
    // Remap the EXACT SAME (bucket=0, slot=0) from loud track (-12 dB) to quiet track (-144 dB),
    // then intentionally inject late stale loud UDP packets AND sequence rollback AFTER the new 0x008D map!
    // Quiet track MUST NEVER flash -12 dB!
    meters.set_subscribed_0087(quiet_key, true);
    wire::MeterDelta008D d_remap;
    d_remap.removed.emplace_back(loud_rec->meter_id, loud_rec->meter_gen);
    d_remap.added.push_back({quiet_rec->meter_id, quiet_rec->meter_gen, 0, 0, mono_fmt, 0, 1, 1, 0});
    meters.apply_008d_delta(d_remap, 2000, 60);  // 60 ms remap pause window

    // Immediately after remap, quiet track MUST report UNAVAILABLE (not loud track's -12 dB!)
    auto q_paused = meters.get_record(quiet_key);
    EXPECT_TRUE(q_paused->availability == MeterAvailability::Unavailable);
    EXPECT_EQ(q_paused->ring_256.size(), 0u);

    // Inject late stale UDP packet from loud track with older frame/seq (rollback 299 < 300) AND within guard window (301 @ t=2010ms)
    auto late_old = make_eubm_single(0, 77, 0, 299, 299, -12.0f);
    meters.ingest_eubm_datagram(late_old.data(), late_old.size(), 77, 2005);
    auto late_guard = make_eubm_single(0, 77, 0, 301, 301, -12.0f);
    meters.ingest_eubm_datagram(late_guard.data(), late_guard.size(), 77, 2010);
    auto q_still_safe = meters.get_record(quiet_key);
    EXPECT_TRUE(q_still_safe->availability == MeterAvailability::Unavailable);
    EXPECT_EQ(q_still_safe->total_valid_updates, 0u);  // Zero loud flash!

    // After guard window expires with strictly newer monotonic frame carrying quiet track's silence (-144.0 dBFS):
    auto fresh_quiet = make_eubm_single(0, 77, 0, 305, 305, -144.0f);
    meters.ingest_eubm_datagram(fresh_quiet.data(), fresh_quiet.size(), 77, 2100);
    auto q_clean = meters.get_record(quiet_key);
    EXPECT_TRUE(q_clean->availability == MeterAvailability::SilenceFloor);
    EXPECT_EQ(q_clean->total_valid_updates, 1u);
    EXPECT_NEAR(q_clean->latest_db, -144.0f, 1e-3);

    // 5. P1-1: Requesting (63, 73) but getting duplicate (63, 63) MUST fail!
    std::vector<RequestedMeterTarget> reqs = {
        {"{TR-1}", 63, -144.0f, 0.2f},
        {"{TR-1}", 73, std::nullopt, 0.2f}
    };
    auto dup_rep = meters.validate_targets(1, 1, reqs, {{"{TR-1}", 63}, {"{TR-1}", 63}});
    EXPECT_TRUE(!dup_rep.ok);
    EXPECT_TRUE(!dup_rep.errors.empty());

    // Abnormal short reply during new assignment fails cleanly & subsequent valid assignment recovers!
    MeterKey recov_key{1, 1, 999, 1, "{TR-RECOV}", 63};
    MeterAssignmentRecord tmp_rec;
    bool newly = false;
    bool fail_assign = meters.ensure_assignment(
        recov_key,
        [](uint32_t, uint32_t) { return wire::AssignResult0014{false, 0, 0, 0}; },
        tmp_rec, newly);
    EXPECT_TRUE(!fail_assign);
    EXPECT_TRUE(alloc.unsafe_count() > 0);
    bool ok_recover = meters.ensure_assignment(
        recov_key,
        [&](uint32_t, uint32_t) { return wire::AssignResult0014{true, 63, next_mid++, 1}; },
        tmp_rec, newly);
    EXPECT_TRUE(ok_recover);
    EXPECT_TRUE(newly);

    return opendof::test::report_and_exit("test_p0_2_metering");
}
