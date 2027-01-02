#include "core/ordered_send_queue.hpp"

#include <utility>

namespace opendof::core {

OrderedSendQueue::OrderedSendQueue(RevalidateFn revalidate_fn, WireSendFn wire_send_fn, AckSendFn ack_send_fn)
    : revalidate_fn_(std::move(revalidate_fn)),
      wire_send_fn_(std::move(wire_send_fn)),
      ack_send_fn_(std::move(ack_send_fn)) {}

OrderedSendQueue::~OrderedSendQueue() {
    stop();
}

void OrderedSendQueue::start() {
    std::lock_guard<std::mutex> lk(mu_);
    if (running_) return;
    running_ = true;
    worker_ = std::thread(&OrderedSendQueue::worker_loop, this);
}

void OrderedSendQueue::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_) return;
        running_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

uint64_t OrderedSendQueue::enqueue(QueuedWriteItem item) {
    std::function<void(WriteLifecycleState, const std::string&)> cb;
    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        id = next_write_id_++;
        item.write_id = id;

        // Coalesce ONLY intermediate continuous values within the exact same gesture & key,
        // preserving TouchBegin -> latest ContinuousValue -> TouchEnd ordering!
        if (item.kind == QueueItemKind::ContinuousValue &&
            item.idempotency == WriteIdempotency::IdempotentCoalescable &&
            !item.coalesce_key.empty() && !queue_.empty()) {
            // Search backwards from tail, stopping at any TouchBegin/TouchEnd boundary for this gesture.
            for (auto it = queue_.rbegin(); it != queue_.rend(); ++it) {
                if (it->gesture_id == item.gesture_id && it->coalesce_key == item.coalesce_key) {
                    if (it->kind == QueueItemKind::ContinuousValue) {
                        it->wire_frame = std::move(item.wire_frame);
                        it->token = item.token;
                        it->enqueued_mono_ms = item.enqueued_mono_ms;
                        if (item.on_state) it->on_state = std::move(item.on_state);
                        coalesced_count_.fetch_add(1);
                        return it->write_id;
                    }
                    break;  // Hit TouchBegin or TouchEnd boundary — do NOT reorder across it!
                }
            }
        }

        cb = item.on_state;
        queue_.push_back(std::move(item));
    }
    if (cb) cb(WriteLifecycleState::Queued, "");
    cv_.notify_one();
    return id;
}

bool OrderedSendQueue::send_sync_ack_now(const std::vector<uint8_t>& ack_frame, std::string& err_out) {
    std::lock_guard<std::mutex> lk(ack_mu_);
    bool ok = false;
    if (ack_send_fn_) {
        ok = ack_send_fn_(ack_frame, err_out);
    } else if (wire_send_fn_) {
        ok = wire_send_fn_(ack_frame, err_out);
    }
    if (ok) sync_ack_count_.fetch_add(1);
    return ok;
}

size_t OrderedSendQueue::cancel_invalid_queued() {
    std::vector<std::tuple<std::function<void(WriteLifecycleState, const std::string&)>, WriteLifecycleState, std::string>> notifications;
    size_t canceled = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::deque<QueuedWriteItem> kept;
        while (!queue_.empty()) {
            auto item = std::move(queue_.front());
            queue_.pop_front();
            auto chk = revalidate_fn_ ? revalidate_fn_(item.token) : TokenCheckResult{true, ""};
            if (!chk.valid) {
                canceled++;
                bool partial = (item.transaction_id != 0 && tx_sent_steps_[item.transaction_id] > 0);
                WriteLifecycleState st = partial ? WriteLifecycleState::AbortedPartialNeedsReconcile
                                                 : WriteLifecycleState::AbortedClean;
                if (partial) {
                    aborted_partial_count_.fetch_add(1);
                } else {
                    aborted_clean_count_.fetch_add(1);
                }
                if (item.on_state) {
                    notifications.emplace_back(std::move(item.on_state), st, chk.reason);
                }
            } else {
                kept.push_back(std::move(item));
            }
        }
        queue_ = std::move(kept);
    }
    for (auto& [cb, st, reason] : notifications) {
        cb(st, reason);
    }
    return canceled;
}

void OrderedSendQueue::mark_in_flight_confirmed(uint64_t write_id) {
    std::function<void(WriteLifecycleState, const std::string&)> cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = in_flight_.find(write_id);
        if (it == in_flight_.end()) return;
        cb = std::move(it->second.on_state);
        in_flight_.erase(it);
    }
    if (cb) cb(WriteLifecycleState::HostConfirmed, "");
}

void OrderedSendQueue::mark_in_flight_unknown(uint64_t write_id, const std::string& reason) {
    std::function<void(WriteLifecycleState, const std::string&)> cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = in_flight_.find(write_id);
        if (it == in_flight_.end()) return;
        cb = std::move(it->second.on_state);
        in_flight_.erase(it);
        outcome_unknown_count_.fetch_add(1);
    }
    if (cb) cb(WriteLifecycleState::OutcomeUnknown, reason);
}

void OrderedSendQueue::set_paused(bool paused) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        paused_ = paused;
    }
    if (!paused) cv_.notify_all();
}

bool OrderedSendQueue::drain_one_for_test() {
    std::unique_lock<std::mutex> lk(mu_);
    if (queue_.empty()) return false;
    return process_one_locked(lk);
}

size_t OrderedSendQueue::queued_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return queue_.size();
}

size_t OrderedSendQueue::in_flight_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return in_flight_.size();
}

size_t OrderedSendQueue::tx_history_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return tx_sent_steps_.size();
}

void OrderedSendQueue::worker_loop() {
    std::unique_lock<std::mutex> lk(mu_);
    while (running_) {
        cv_.wait(lk, [&]() { return !running_ || (!paused_ && !queue_.empty()); });
        if (!running_) break;
        if (paused_ || queue_.empty()) continue;
        process_one_locked(lk);
    }
}

bool OrderedSendQueue::process_one_locked(std::unique_lock<std::mutex>& lk) {
    auto item = std::move(queue_.front());
    queue_.pop_front();

    // LAST CANCELLABLE POINT: Revalidate OperationToken right before handoff to transport!
    auto chk = revalidate_fn_ ? revalidate_fn_(item.token) : TokenCheckResult{true, ""};
    if (!chk.valid) {
        bool partial = (item.transaction_id != 0 && tx_sent_steps_[item.transaction_id] > 0);
        WriteLifecycleState st = partial ? WriteLifecycleState::AbortedPartialNeedsReconcile
                                         : WriteLifecycleState::AbortedClean;
        if (partial) {
            aborted_partial_count_.fetch_add(1);
        } else {
            aborted_clean_count_.fetch_add(1);
        }
        auto cb = std::move(item.on_state);
        lk.unlock();
        if (cb) cb(st, chk.reason);
        lk.lock();
        return true;
    }

    // Mark IN_FLIGHT_WIRE before releasing lock to perform blocking network send (never hold state lock over I/O!).
    constexpr size_t kMaxTrackedInFlight = 512;
    constexpr size_t kMaxTrackedTx = 512;
    uint64_t wid = item.write_id;
    uint64_t txid = item.transaction_id;
    uint32_t step_index = item.step_index;
    uint32_t total_steps = item.total_steps;
    auto wire_frame = std::move(item.wire_frame);
    int hold_ms = item.hold_after_ms;
    auto cb = item.on_state;
    // Only retain in_flight_ entries when caller tracks lifecycle via on_state (prevents unbounded RSS growth
    // under 100k+ fire-and-forget fader/pan/switch frames!). Also cap tracked entries as a hard memory guard.
    if (cb) {
        if (in_flight_.size() >= kMaxTrackedInFlight) {
            in_flight_.erase(in_flight_.begin());
        }
        in_flight_[wid] = item;  // wire_frame was already moved out -> minimal footprint
    }
    if (txid != 0 && total_steps > 1) {
        if (tx_sent_steps_.size() >= kMaxTrackedTx && tx_sent_steps_.count(txid) == 0) {
            tx_sent_steps_.erase(tx_sent_steps_.begin());
        }
        tx_sent_steps_[txid] += 1;
        if (step_index + 1 >= total_steps) {
            tx_sent_steps_.erase(txid);
        }
    }
    lk.unlock();

    if (cb) cb(WriteLifecycleState::InFlightWire, "");

    std::string send_err;
    bool sent_ok = wire_send_fn_ ? wire_send_fn_(wire_frame, send_err) : false;

    if (sent_ok) {
        sent_count_.fetch_add(1);
        if (hold_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
        }
    } else {
        // Transport failed while handing off -> OutcomeUnknown (NO blind retry of non-idempotent writes!).
        if (cb) {
            mark_in_flight_unknown(wid, send_err.empty() ? "transport_send_failed" : send_err);
        } else {
            outcome_unknown_count_.fetch_add(1);
        }
    }

    lk.lock();
    return true;
}

}  // namespace opendof::core
