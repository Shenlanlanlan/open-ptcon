#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace opendof::core {

enum class LatencyPhase {
    FirstReady,
    Steady,
    Recovery
};

inline const char* latency_phase_name(LatencyPhase p) {
    switch (p) {
        case LatencyPhase::FirstReady: return "first_ready";
        case LatencyPhase::Steady: return "steady";
        case LatencyPhase::Recovery: return "recovery";
    }
    return "steady";
}

struct LatencySample {
    std::string metric_name;   // e.g. "action_to_host_confirm_ms", "host_auto_to_device_rx_ms", "bank_local_ms"
    LatencyPhase phase{LatencyPhase::Steady};
    double duration_ms{0.0};
    uint64_t conn_epoch{0};
    uint64_t session_instance_id{0};
    uint64_t topology_rev{0};
};

struct SlotCounter {
    uint64_t active_rx{0};
    uint64_t active_forwarded{0};
    uint64_t quarantined_rx{0};
    uint64_t quarantined_forwarded{0};  // Must ALWAYS remain 0!
    uint64_t slot_gen{0};
};

struct LatencyStats {
    size_t count{0};
    double p50_ms{0.0};
    double p95_ms{0.0};
    double max_ms{0.0};
};

// P1-3 inline real-time metrics collector (no tail-window log scanning!).
class MetricsCollector {
public:
    void record_slot_rx(uint32_t slot, uint64_t slot_gen, bool quarantined, bool forwarded);
    void record_unknown_slot_rx(uint32_t slot);
    void record_latency(const LatencySample& sample);
    void increment_counter(const std::string& name, uint64_t delta = 1);

    SlotCounter get_slot_counter(uint32_t slot) const;
    uint64_t get_counter(const std::string& name) const;
    uint64_t total_quarantined_forwarded() const;
    std::vector<LatencySample> snapshot_latencies() const;
    LatencyStats compute_latency_stats(const std::string& metric_name) const;
    std::string to_json_summary() const;
    void reset();

private:
    mutable std::mutex mu_;
    std::map<uint32_t, SlotCounter> slot_counters_;
    std::map<std::string, uint64_t> named_counters_;
    std::vector<LatencySample> latencies_;
};

}  // namespace opendof::core
