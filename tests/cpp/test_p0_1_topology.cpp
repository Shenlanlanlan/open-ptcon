#include "core/metrics.hpp"
#include "core/slot_allocator.hpp"
#include "core/topology_subscription.hpp"
#include "test_harness.hpp"

using namespace opendof::core;

namespace {

TrackSnapshot make_track(uint32_t idx, uint32_t hid, uint32_t gen, const std::string& guid, const std::string& name) {
    TrackSnapshot t;
    t.index = idx;
    t.key = {hid, gen, guid};
    t.name = name;
    return t;
}

}  // namespace

int main() {
    SlotAllocator alloc;
    MetricsCollector metrics;
    TopologyAndSubscriptionManager topo(alloc, metrics, "client-test-1");
    topo.begin_new_connection_epoch(1, 1);

    auto t1 = make_track(0, 100, 1, "{G1}", "Track 1");
    auto t2 = make_track(1, 101, 1, "{G2}", "Track 2");
    topo.apply_track_enumeration({t1, t2}, std::make_pair(10u, 1u));

    // 1. Shared upstream consumer refcounting (Device A + Device B watch Track 1 -> single 0x0014!)
    bool need_0014 = false, need_006f_on = false;
    auto slotA = topo.acquire_strip_consumer(t1.key, "devA", need_0014, need_006f_on);
    EXPECT_TRUE(slotA.has_value());
    EXPECT_TRUE(need_0014);
    EXPECT_TRUE(need_006f_on);

    auto slotB = topo.acquire_strip_consumer(t1.key, "devB", need_0014, need_006f_on);
    EXPECT_TRUE(slotB.has_value());
    EXPECT_EQ(slotB->fader_local_slot, slotA->fader_local_slot);
    EXPECT_TRUE(!need_0014);  // Shared upstream — zero duplicate 0x0014!

    // Device A holds touch on Track 1 while Device B banks away and PT inserts Track 0!
    TouchLease leaseA;
    EXPECT_TRUE(topo.begin_touch("devA", 42, t1.key, true, 1000, leaseA));
    uint32_t proc_id = 0;
    bool need_off = false;
    EXPECT_TRUE(topo.release_strip_consumer(t1.key, "devB", proc_id, need_off));
    EXPECT_TRUE(!need_off);  // devA still consumes Track 1!

    // PT inserts a new track before Track 1 (in-session edit!)
    auto t0 = make_track(0, 102, 1, "{G0}", "Inserted");
    auto t1_shifted = make_track(1, 100, 1, "{G1}", "Track 1");
    auto t2_shifted = make_track(2, 101, 1, "{G2}", "Track 2");
    auto diff_ins = topo.apply_track_enumeration({t0, t1_shifted, t2_shifted}, std::make_pair(10u, 1u));
    EXPECT_TRUE(diff_ins.kind == TopologyChangeKind::InSessionEdit);
    EXPECT_EQ(diff_ins.new_session_instance_id, 1u);  // Session instance UNCHANGED!
    EXPECT_EQ(diff_ins.retained_tracks.size(), 1u);
    EXPECT_TRUE(diff_ins.retained_tracks[0] == t1.key);
    EXPECT_EQ(diff_ins.slots_to_close_same_session.size(), 0u);
    EXPECT_TRUE(!diff_ins.reconnect_required);

    // Device A's touch gesture on Track 1 survives and stays bound to original Track 1 (not Track 0)!
    EXPECT_TRUE(topo.can_device_write_fader("devA", t1.key, 42));
    auto fb_ok = topo.evaluate_inbound_slot_callback(slotA->fader_local_slot);
    EXPECT_TRUE(fb_ok.forward_to_bridge);
    EXPECT_TRUE(fb_ok.track.has_value() && *fb_ok.track == t1.key);

    // 2. Delete Track 1 while in-session -> Track 1 slot quarantined, NEVER forwarded!
    auto diff_del = topo.apply_track_enumeration({t0, t2_shifted}, std::make_pair(10u, 1u));
    EXPECT_TRUE(diff_del.kind == TopologyChangeKind::InSessionEdit);
    EXPECT_EQ(diff_del.slots_to_close_same_session.size(), 1u);
    EXPECT_EQ(topo.active_touch_count(), 0u);  // Touch aborted when target deleted!

    // Stale callback arriving on quarantined slot MUST be muted (0 forwarded!)
    auto fb_muted = topo.evaluate_inbound_slot_callback(slotA->fader_local_slot);
    EXPECT_TRUE(!fb_muted.forward_to_bridge);
    EXPECT_EQ(metrics.total_quarantined_forwarded(), 0u);

    // Confirm closed, then inject unexpected callback -> escalates reconnect!
    topo.confirm_quarantined_slot_closed(slotA->fader_local_slot, true);
    auto fb_late = topo.evaluate_inbound_slot_callback(slotA->fader_local_slot);
    EXPECT_TRUE(!fb_late.forward_to_bridge);
    EXPECT_TRUE(fb_late.reconnect_required);
    EXPECT_TRUE(topo.reconnect_escalation_pending());
    EXPECT_EQ(metrics.total_quarantined_forwarded(), 0u);

    // 3. Same-GUID clone switch (R5 Copy1 -> Copy2: handle_gen shifts 1 -> 2 on all tracks)
    topo.begin_new_connection_epoch(2, 2);
    auto c1_t1 = make_track(0, 100, 20, "{SAME-GUID-1}", "Vocal");
    topo.apply_track_enumeration({c1_t1}, std::make_pair(10u, 1u));
    auto c1_slot = topo.acquire_strip_consumer(c1_t1.key, "devA", need_0014, need_006f_on);
    EXPECT_TRUE(c1_slot.has_value());

    // Switch to clone copy: same GUID, shifted handle_gen 20 -> 21!
    auto c2_t1 = make_track(0, 100, 21, "{SAME-GUID-1}", "Vocal");
    auto diff_clone = topo.apply_track_enumeration({c2_t1}, std::make_pair(10u, 1u));
    EXPECT_TRUE(diff_clone.kind == TopologyChangeKind::SessionSwitch);
    EXPECT_EQ(diff_clone.new_session_instance_id, 3u);
    // CRITICAL P0-1 INVARIANT: ZERO same-session releases emitted for old-session handles!
    EXPECT_EQ(diff_clone.slots_to_close_same_session.size(), 0u);
    EXPECT_EQ(diff_clone.stale_session_quarantined.size(), 1u);
    EXPECT_TRUE(diff_clone.reconnect_required);

    // Stale callback from old session slot MUST be muted & escalate reconnect!
    auto fb_stale = topo.evaluate_inbound_slot_callback(c1_slot->fader_local_slot);
    EXPECT_TRUE(!fb_stale.forward_to_bridge);
    EXPECT_TRUE(fb_stale.reconnect_required);
    EXPECT_EQ(metrics.total_quarantined_forwarded(), 0u);

    // 4. Slot allocator wrap-around test (60,000 ephemeral allocations never collide with active persistent slot!)
    SlotAllocator wrap_alloc;
    auto perm = wrap_alloc.allocate(2, SlotPoolKind::PersistentStrip);
    EXPECT_TRUE(perm.has_value());
    for (int i = 0; i < 60000; ++i) {
        auto tmp = wrap_alloc.allocate(2, SlotPoolKind::EphemeralTemp);
        EXPECT_TRUE(tmp.has_value());
        EXPECT_TRUE(*tmp != *perm && *tmp + 1 != *perm && *tmp != *perm + 1);
        wrap_alloc.release(*tmp, 2, SlotPoolKind::EphemeralTemp, true);
    }

    // 6. Session-switch detection via 0x000A session signature change even when track GUIDs/handles look identical!
    {
        SlotAllocator alloc;
        MetricsCollector metrics;
        TopologyAndSubscriptionManager mgr(alloc, metrics, "cli_sig");
        mgr.begin_new_connection_epoch(1, 1);

        TrackSnapshot t1;
        t1.index = 0;
        t1.key = {100, 1, "{AAA-111}"};
        t1.name = "Lead";
        auto d0 = mgr.apply_track_enumeration({t1}, std::nullopt, "/tmp/Mix_A/Mix_A.ptx");
        EXPECT_EQ(d0.new_session_instance_id, 1u);

        bool n14 = false, n6f = false;
        EXPECT_TRUE(mgr.acquire_strip_consumer(t1.key, "devA", n14, n6f).has_value());

        // Same GUID & handle, different 0x000A session path -> MUST classify as SessionSwitch!
        auto d1 = mgr.apply_track_enumeration({t1}, std::nullopt, "/tmp/Mix_B/Mix_B.ptx");
        EXPECT_TRUE(d1.kind == TopologyChangeKind::SessionSwitch);
        EXPECT_EQ(d1.new_session_instance_id, 2u);
        EXPECT_TRUE(d1.reconnect_required);
        EXPECT_EQ(d1.slots_to_close_same_session.size(), 0u);  // NEVER release old-session handles on new session!
        EXPECT_EQ(d1.stale_session_quarantined.size(), 1u);
    }

    return opendof::test::report_and_exit("test_p0_1_topology");
}
