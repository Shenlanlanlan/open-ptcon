#include "core/metrics.hpp"

#include <sstream>

namespace opendof::core {

void MetricsCollector::record_slot_rx(uint32_t slot, uint64_t slot_gen, bool quarantined, bool forwarded) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& c = slot_counters_[slot];
    c.slot_gen = slot_gen;
    if (quarantined) {
        c.quarantined_rx += 1;
        if (forwarded) c.quarantined_forwarded += 1;
    } else {
        c.active_rx += 1;
        if (forwarded) c.active_forwarded += 1;
    }
}

void MetricsCollector::record_unknown_slot_rx(uint32_t slot) {
    std::lock_guard<std::mutex> lk(mu_);
    named_counters_["unknown_slot_rx_total"] += 1;
    slot_counters_[slot].quarantined_rx += 1;
}

void MetricsCollector::record_latency(const LatencySample& sample) {
    std::lock_guard<std::mutex> lk(mu_);
    latencies_.push_back(sample);
}

void MetricsCollector::increment_counter(const std::string& name, uint64_t delta) {
    std::lock_guard<std::mutex> lk(mu_);
    named_counters_[name] += delta;
}

SlotCounter MetricsCollector::get_slot_counter(uint32_t slot) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = slot_counters_.find(slot);
    if (it == slot_counters_.end()) return {};
    return it->second;
}

uint64_t MetricsCollector::get_counter(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = named_counters_.find(name);
    return it == named_counters_.end() ? 0 : it->second;
}

uint64_t MetricsCollector::total_quarantined_forwarded() const {
    std::lock_guard<std::mutex> lk(mu_);
    uint64_t sum = 0;
    for (const auto& [_, c] : slot_counters_) {
        sum += c.quarantined_forwarded;
    }
    return sum;
}

std::vector<LatencySample> MetricsCollector::snapshot_latencies() const {
    std::lock_guard<std::mutex> lk(mu_);
    return latencies_;
}

std::string MetricsCollector::to_json_summary() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream oss;
    oss << "{\"counters\":{";
    bool first = true;
    for (const auto& [k, v] : named_counters_) {
        if (!first) oss << ",";
        first = false;
        oss << "\"" << k << "\":" << v;
    }
    oss << "},\"slot_count\":" << slot_counters_.size()
        << ",\"latency_samples\":" << latencies_.size() << "}";
    return oss.str();
}

void MetricsCollector::reset() {
    std::lock_guard<std::mutex> lk(mu_);
    slot_counters_.clear();
    named_counters_.clear();
    latencies_.clear();
}

}  // namespace opendof::core
