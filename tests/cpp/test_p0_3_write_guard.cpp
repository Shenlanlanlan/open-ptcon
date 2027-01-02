#include "core/metrics.hpp"
#include "core/ordered_send_queue.hpp"
#include "core/slot_allocator.hpp"
#include "core/topology_subscription.hpp"
#include "core/wire.hpp"
#include "test_harness.hpp"

#include <vector>

using namespace opendof::core;

int main() {
    SlotAllocator alloc;
    MetricsCollector metrics;
    TopologyAndSubscriptionManager topo(alloc, metrics, "client-p03");
    topo.begin_new_connection_epoch(1, 1);

    TrackSnapshot tr1;
    tr1.index = 0;
    tr1.key = {100, 1, "{G1}"};
    tr1.name = "Lead";
    TrackSnapshot tr2;
    tr2.index = 1;
    tr2.key = {101, 1, "{G2}"};
    tr2.name = "Bass";
    topo.apply_track_enumeration({tr1, tr2}, std::make_pair(10u, 1u));

    std::vector<std::vector<uint8_t>> sent_wire_frames;
    std::vector<std::vector<uint8_t>> sent_ack_frames;
    bool fail_next_send = false;

    OrderedSendQueue q(
        [&](const OperationToken& tok) { return topo.validate_token(tok); },
        [&](const std::vector<uint8_t>& frame, std::string& err) {
            if (fail_next_send) {
                err = "simulated_transport_drop";
                return false;
            }
            sent_wire_frames.push_back(frame);
            return true;
        },
        [&](const std::vector<uint8_t>& ack, std::string&) {
            sent_ack_frames.push_back(ack);
            return true;
        });

    // 1. Codex M0 Product Acceptance Scenario:
    // Block the send queue -> enqueue multi-step plugin unmount (2 frames) -> switch session on SAME connection ->
    // release queue -> ZERO stale frames may leave the client!
    q.set_paused(true);
    auto tok_v1 = topo.issue_token(tr1.key, 5001, 1, 0, true);
    std::vector<WriteLifecycleState> states1, states2;

    QueuedWriteItem step1;
    step1.transaction_id = 77;
    step1.step_index = 0;
    step1.total_steps = 2;
    step1.idempotency = WriteIdempotency::NonIdempotent;
    step1.token = tok_v1;
    step1.wire_frame = wire::build_control_value_0046(1, 5001, 1, 0x77AA, 1, 0, 1, 1);
    step1.on_state = [&](WriteLifecycleState s, const std::string&) { states1.push_back(s); };

    QueuedWriteItem step2 = step1;
    step2.step_index = 1;
    step2.wire_frame = wire::build_control_value_0046(1, 5001, 1, 0x77AA, 0, 0, 1, 2);
    step2.on_state = [&](WriteLifecycleState s, const std::string&) { states2.push_back(s); };

    q.enqueue(step1);
    q.enqueue(step2);
    EXPECT_EQ(q.queued_count(), 2u);

    // High-priority sync ACK (0x0045 / 0x0015) MUST bypass paused write queue immediately!
    std::string ack_err;
    wire::DofFrame cb_0015{wire::OBJ_NODE, wire::IFACE_NODE, 0, 0x0015, wire::KIND_NODE, {}};
    auto ack_0015 = wire::build_sync_callback_ack(cb_0015);
    EXPECT_TRUE(ack_0015.has_value());
    EXPECT_TRUE(q.send_sync_ack_now(*ack_0015, ack_err));
    EXPECT_EQ(sent_ack_frames.size(), 1u);

    // Same-connection clone switch occurs WHILE items are queued!
    TrackSnapshot tr1_clone = tr1;
    tr1_clone.key.handle_gen = 2;
    TrackSnapshot tr2_clone = tr2;
    tr2_clone.key.handle_gen = 2;
    topo.apply_track_enumeration({tr1_clone, tr2_clone}, std::make_pair(10u, 1u));

    // Drain queue now -> BOTH frames aborted at last cancellable point, ZERO bytes sent!
    while (q.drain_one_for_test()) {}
    EXPECT_EQ(sent_wire_frames.size(), 0u);
    EXPECT_EQ(q.aborted_clean_count(), 2u);
    EXPECT_TRUE(!states1.empty() && states1.back() == WriteLifecycleState::AbortedClean);
    EXPECT_TRUE(!states2.empty() && states2.back() == WriteLifecycleState::AbortedClean);

    // 2. Partial multi-step write: step 1 already sent -> target track deleted before step 2 ->
    // step 2 MUST return AbortedPartialNeedsReconcile (NOT ok, NO blind replay)!
    auto tok_v2 = topo.issue_token(tr1_clone.key, 6001, 1, 0, true);
    WriteLifecycleState s2_final = WriteLifecycleState::Queued;
    QueuedWriteItem p1;
    p1.transaction_id = 88;
    p1.step_index = 0;
    p1.total_steps = 2;
    p1.idempotency = WriteIdempotency::NonIdempotent;
    p1.token = tok_v2;
    p1.wire_frame = wire::build_control_value_0046(1, 6001, 1, 0x77AA, 1, 0, 1, 3);
    QueuedWriteItem p2 = p1;
    p2.step_index = 1;
    p2.wire_frame = wire::build_control_value_0046(1, 6001, 1, 0x77AA, 0, 0, 1, 4);
    p2.on_state = [&](WriteLifecycleState s, const std::string&) { s2_final = s; };

    q.enqueue(p1);
    q.enqueue(p2);
    EXPECT_TRUE(q.drain_one_for_test());  // Step 1 leaves wire
    EXPECT_EQ(sent_wire_frames.size(), 1u);

    // Delete tr1_clone mid-transaction!
    topo.apply_track_enumeration({tr2_clone}, std::make_pair(10u, 1u));
    EXPECT_TRUE(q.drain_one_for_test());  // Step 2 revalidates and aborts partial!
    EXPECT_EQ(sent_wire_frames.size(), 1u);  // No second frame sent!
    EXPECT_TRUE(s2_final == WriteLifecycleState::AbortedPartialNeedsReconcile);
    EXPECT_EQ(q.aborted_partial_count(), 1u);

    // 3. In-flight transport loss on NonIdempotent Toggle/Rec -> OutcomeUnknown, ZERO automatic retry!
    auto tok_toggle = topo.issue_token(tr2_clone.key);
    WriteLifecycleState toggle_final = WriteLifecycleState::Queued;
    fail_next_send = true;
    QueuedWriteItem t_item;
    t_item.idempotency = WriteIdempotency::NonIdempotent;
    t_item.token = tok_toggle;
    t_item.wire_frame = wire::build_control_value_0046(1, tr2_clone.key.handle_id, tr2_clone.key.handle_gen, 0x77AA, 1, 0, 1, 5);
    t_item.on_state = [&](WriteLifecycleState s, const std::string&) { toggle_final = s; };
    q.enqueue(t_item);
    EXPECT_TRUE(q.drain_one_for_test());
    EXPECT_TRUE(toggle_final == WriteLifecycleState::OutcomeUnknown);
    EXPECT_EQ(q.outcome_unknown_count(), 1u);
    EXPECT_EQ(q.queued_count(), 0u);  // Zero blind retry!
    fail_next_send = false;

    // 4. Continuous fader gesture coalescing preserves TouchBegin -> latest ContinuousValue -> TouchEnd order!
    sent_wire_frames.clear();
    auto tok_fad = topo.issue_token(tr2_clone.key);
    auto make_fad = [&](QueueItemKind kind, uint32_t val, uint32_t et) {
        QueuedWriteItem it;
        it.gesture_id = 999;
        it.coalesce_key = "fader:{G2}";
        it.kind = kind;
        it.idempotency = (kind == QueueItemKind::ContinuousValue) ? WriteIdempotency::IdempotentCoalescable
                                                                  : WriteIdempotency::NonIdempotent;
        it.token = tok_fad;
        it.wire_frame = wire::build_control_value_0046(1, tr2_clone.key.handle_id, tr2_clone.key.handle_gen, 0x77AA, val, et, 1, 10);
        return it;
    };
    q.enqueue(make_fad(QueueItemKind::TouchBegin, 1, 1));
    q.enqueue(make_fad(QueueItemKind::ContinuousValue, 100, 0));
    q.enqueue(make_fad(QueueItemKind::ContinuousValue, 250, 0));
    q.enqueue(make_fad(QueueItemKind::ContinuousValue, 512, 0));
    q.enqueue(make_fad(QueueItemKind::TouchEnd, 0, 1));

    // Only 3 queued items remain: TouchBegin(1), ContinuousValue(512), TouchEnd(0)!
    EXPECT_EQ(q.queued_count(), 3u);
    EXPECT_EQ(q.coalesced_count(), 2u);
    while (q.drain_one_for_test()) {}
    EXPECT_EQ(sent_wire_frames.size(), 3u);

    // 5. Disconnect clears local touches and explicitly flags host_reconcile_needed!
    TouchLease lease;
    EXPECT_TRUE(topo.begin_touch("phone1", 10, tr2_clone.key, false, 5000, lease));
    auto disc_rels = topo.handle_host_disconnected();
    EXPECT_EQ(disc_rels.size(), 1u);
    EXPECT_TRUE(!disc_rels[0].send_wire_touch_off);
    EXPECT_TRUE(disc_rels[0].host_reconcile_needed);
    EXPECT_EQ(topo.active_touch_count(), 0u);

    // 6. 100,000-op Endurance Memory Bound Test (35-min soak regression guard):
    // Fire-and-forget writes MUST NOT accumulate in in_flight_ or tx_sent_steps_,
    // and tracked on_state writes MUST stay strictly capped (<= 512)!
    {
        topo.begin_new_connection_epoch(2, 2);
        topo.apply_track_enumeration({tr1, tr2}, std::make_pair(11u, 1u));
        uint64_t sink_count = 0;
        OrderedSendQueue q_endurance(
            [&](const OperationToken& tok) { return topo.validate_token(tok); },
            [&](const std::vector<uint8_t>&, std::string&) {
                sink_count++;
                return true;
            });
        q_endurance.set_paused(true);
        auto tok_end = topo.issue_token(tr1.key);
        const auto base_frame = wire::build_control_value_0046(1, 100, 1, 0x77AA, 512, 0, 1, 0);

        for (uint32_t i = 0; i < 100000; ++i) {
            QueuedWriteItem it;
            it.token = tok_end;
            it.transaction_id = (i % 10 == 0) ? (1000u + i) : 0u;
            it.step_index = 0;
            it.total_steps = 1;
            it.wire_frame = base_frame;
            q_endurance.enqueue(std::move(it));
            EXPECT_TRUE(q_endurance.drain_one_for_test());
        }
        EXPECT_EQ(sink_count, 100000u);
        EXPECT_EQ(q_endurance.in_flight_count(), 0u);
        EXPECT_EQ(q_endurance.tx_history_count(), 0u);

        // Even 1,000 tracked on_state writes without host confirmation MUST stay capped <= 512!
        for (uint32_t i = 0; i < 1000; ++i) {
            QueuedWriteItem it;
            it.token = tok_end;
            it.transaction_id = 500000u + i;
            it.step_index = 0;
            it.total_steps = 2;
            it.wire_frame = base_frame;
            it.on_state = [](WriteLifecycleState, const std::string&) {};
            q_endurance.enqueue(std::move(it));
            EXPECT_TRUE(q_endurance.drain_one_for_test());
        }
        EXPECT_TRUE(q_endurance.in_flight_count() <= 512u);
        EXPECT_TRUE(q_endurance.tx_history_count() <= 512u);
    }

    return opendof::test::report_and_exit("test_p0_3_write_guard");
}
