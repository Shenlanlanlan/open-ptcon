#include "core/metrics.hpp"

#include <algorithm>
#include <iomanip>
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
    constexpr size_t kMaxSamples = 4096;
    if (latencies_.size() >= kMaxSamples) {
        latencies_.erase(latencies_.begin(), latencies_.begin() + 512);
    }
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

LatencyStats MetricsCollector::compute_latency_stats(const std::string& metric_name) const {
    std::vector<double> vals;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& s : latencies_) {
            if (s.metric_name == metric_name) vals.push_back(s.duration_ms);
        }
    }
    LatencyStats st;
    if (vals.empty()) return st;
    std::sort(vals.begin(), vals.end());
    st.count = vals.size();
    st.p50_ms = vals[vals.size() / 2];
    st.p95_ms = vals[std::min(vals.size() - 1, (vals.size() * 95) / 100)];
    st.max_ms = vals.back();
    return st;
}

std::string MetricsCollector::to_json_summary() const {
    auto s_confirm = compute_latency_stats("action_to_host_confirm_ms");
    auto s_dev_rx = compute_latency_stats("host_auto_to_device_rx_ms");
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "{\"counters\":{";
    bool first = true;
    for (const auto& [k, v] : named_counters_) {
        if (!first) oss << ",";
        first = false;
        oss << "\"" << k << "\":" << v;
    }
    oss << "},\"slot_count\":" << slot_counters_.size()
        << ",\"latency_samples\":" << latencies_.size()
        << ",\"action_to_host_confirm_ms\":{\"count\":" << s_confirm.count
        << ",\"p50\":" << s_confirm.p50_ms << ",\"p95\":" << s_confirm.p95_ms << ",\"max\":" << s_confirm.max_ms << "}"
        << ",\"host_auto_to_device_rx_ms\":{\"count\":" << s_dev_rx.count
        << ",\"p50\":" << s_dev_rx.p50_ms << ",\"p95\":" << s_dev_rx.p95_ms << ",\"max\":" << s_dev_rx.max_ms << "}}";
    return oss.str();
}

void MetricsCollector::reset() {
    std::lock_guard<std::mutex> lk(mu_);
    slot_counters_.clear();
    named_counters_.clear();
    latencies_.clear();
}

}  // namespace opendof::core
