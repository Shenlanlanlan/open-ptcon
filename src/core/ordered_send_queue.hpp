#pragma once

#include "core/types.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace opendof::core {

enum class QueueItemKind {
    TouchBegin,
    ContinuousValue,
    TouchEnd,
    GenericWrite
};

struct QueuedWriteItem {
    uint64_t write_id{0};
    uint64_t transaction_id{0};
    uint32_t step_index{0};
    uint32_t total_steps{1};
    uint64_t gesture_id{0};
    std::string coalesce_key;  // Non-empty only for coalescable continuous values within same gesture
    QueueItemKind kind{QueueItemKind::GenericWrite};
    WriteIdempotency idempotency{WriteIdempotency::NonIdempotent};
    OperationToken token;
    std::vector<uint8_t> wire_frame;
    int64_t enqueued_mono_ms{0};
    int hold_after_ms{0};  // Optional momentary button press hold duration (e.g. 25ms for PT switches/transport)
    std::function<void(WriteLifecycleState, const std::string&)> on_state;
};

// P0-3 Single Ordered Send Path:
// - Revalidates OperationToken at the LAST cancellable point before calling transport send().
// - Never holds the coordinator state lock while waiting on network I/O.
// - Provides an independent high-priority sync ACK path so inbound 0x0045/0x0004/0x0015 ACKs are never stalled.
// - Coalesces intermediate QUEUED continuous values while preserving touch_begin -> latest -> touch_end order.
// - Tracks 4-state lifecycle and NEVER blindly retries non-idempotent operations on OutcomeUnknown.
class OrderedSendQueue {
public:
    using RevalidateFn = std::function<TokenCheckResult(const OperationToken&)>;
    using WireSendFn = std::function<bool(const std::vector<uint8_t>& frame, std::string& err_out)>;
    using AckSendFn = std::function<bool(const std::vector<uint8_t>& frame, std::string& err_out)>;

    OrderedSendQueue(RevalidateFn revalidate_fn, WireSendFn wire_send_fn, AckSendFn ack_send_fn = nullptr);
    ~OrderedSendQueue();

    void start();
    void stop();

    // Enqueue a write frame carrying its original OperationToken.
    uint64_t enqueue(QueuedWriteItem item);

    // High-priority synchronous callback ACK bypass (never waits behind queued writes!).
    bool send_sync_ack_now(const std::vector<uint8_t>& ack_frame, std::string& err_out);

    // Notify queue that a transaction/epoch/topology changed so queued items can be purged eagerly.
    size_t cancel_invalid_queued();

    // Confirm or fail an IN_FLIGHT_WIRE write (e.g. host confirmed vs transport dropped).
    void mark_in_flight_confirmed(uint64_t write_id);
    void mark_in_flight_unknown(uint64_t write_id, const std::string& reason);

    // Deterministic test controls: pause/resume draining (allows testing mid-queue invalidation!).
    void set_paused(bool paused);
    bool drain_one_for_test();

    size_t queued_count() const;
    size_t in_flight_count() const;
    size_t tx_history_count() const;
    uint64_t sent_frame_count() const { return sent_count_.load(); }
    uint64_t aborted_clean_count() const { return aborted_clean_count_.load(); }
    uint64_t aborted_partial_count() const { return aborted_partial_count_.load(); }
    uint64_t outcome_unknown_count() const { return outcome_unknown_count_.load(); }
    uint64_t coalesced_count() const { return coalesced_count_.load(); }
    uint64_t sync_ack_count() const { return sync_ack_count_.load(); }

private:
    void worker_loop();
    bool process_one_locked(std::unique_lock<std::mutex>& lk);

    RevalidateFn revalidate_fn_;
    WireSendFn wire_send_fn_;
    AckSendFn ack_send_fn_;

    mutable std::mutex mu_;
    std::mutex ack_mu_;  // Independent mutex so sync ACKs NEVER wait on write queue or state lock!
    std::condition_variable cv_;
    std::deque<QueuedWriteItem> queue_;
    std::map<uint64_t, uint32_t> tx_sent_steps_;  // transaction_id -> count of steps already sent to wire
    std::map<uint64_t, QueuedWriteItem> in_flight_;

    bool running_{false};
    bool paused_{false};
    uint64_t next_write_id_{1};
    std::thread worker_;

    std::atomic<uint64_t> sent_count_{0};
    std::atomic<uint64_t> aborted_clean_count_{0};
    std::atomic<uint64_t> aborted_partial_count_{0};
    std::atomic<uint64_t> outcome_unknown_count_{0};
    std::atomic<uint64_t> coalesced_count_{0};
    std::atomic<uint64_t> sync_ack_count_{0};
};

}  // namespace opendof::core
