#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_set>

namespace opendof::core {

enum class SlotPoolKind {
    PersistentStrip,
    PersistentMeter,
    EphemeralTemp
};

// Partitioned local slot allocator enforcing Rev 5 / R6 collision-free wrap-around
// and explicit unsafe-slot quarantine on unconfirmed releases.
class SlotAllocator {
public:
    static constexpr uint32_t kPoolMin = 0x0400;
    static constexpr uint32_t kPoolMax = 0xE000;

    SlotAllocator(uint32_t pool_min = kPoolMin, uint32_t pool_max = kPoolMax);

    // Allocates contiguous [base, base + step). Returns std::nullopt when pool exhausted (never collides!).
    std::optional<uint32_t> allocate(uint32_t step, SlotPoolKind kind);

    // Release a previously allocated range. If safe==false, moves all slots to unsafe_slots quarantine.
    void release(uint32_t base, uint32_t step, SlotPoolKind kind, bool safe);

    // Clear all pools on clean conn_epoch reset.
    void reset_for_new_epoch();

    size_t reserved_count() const;
    size_t active_temp_count() const;
    size_t unsafe_count() const;
    bool is_occupied(uint32_t slot) const;

private:
    mutable std::mutex mu_;
    uint32_t pool_min_;
    uint32_t pool_max_;
    uint32_t cursor_;
    std::unordered_set<uint32_t> reserved_strip_;
    std::unordered_set<uint32_t> reserved_meter_;
    std::unordered_set<uint32_t> active_temp_;
    std::unordered_set<uint32_t> unsafe_slots_;
};

// RAII guard for ephemeral temporary 0x002F binds guaranteeing release or quarantine.
class ScopedTempSlot {
public:
    ScopedTempSlot(SlotAllocator& alloc, uint32_t base, uint32_t step)
        : alloc_(&alloc), base_(base), step_(step) {}
    ~ScopedTempSlot() {
        if (active_) {
            alloc_->release(base_, step_, SlotPoolKind::EphemeralTemp, release_safe_);
        }
    }
    ScopedTempSlot(const ScopedTempSlot&) = delete;
    ScopedTempSlot& operator=(const ScopedTempSlot&) = delete;

    uint32_t base() const { return base_; }
    void mark_unsafe() { release_safe_ = false; }
    void dismiss_epoch_changed() { active_ = false; }

private:
    SlotAllocator* alloc_;
    uint32_t base_;
    uint32_t step_;
    bool active_{true};
    bool release_safe_{true};
};

}  // namespace opendof::core
