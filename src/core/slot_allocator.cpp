#include "core/slot_allocator.hpp"

namespace opendof::core {

SlotAllocator::SlotAllocator(uint32_t pool_min, uint32_t pool_max)
    : pool_min_(pool_min), pool_max_(pool_max), cursor_(pool_min) {}

std::optional<uint32_t> SlotAllocator::allocate(uint32_t step, SlotPoolKind kind) {
    if (step == 0 || pool_max_ <= pool_min_) return std::nullopt;
    std::lock_guard<std::mutex> lk(mu_);
    const uint32_t span = pool_max_ - pool_min_;
    if (step > span) return std::nullopt;

    auto blocked = [&](uint32_t s) {
        return reserved_strip_.count(s) > 0 ||
               reserved_meter_.count(s) > 0 ||
               active_temp_.count(s) > 0 ||
               unsafe_slots_.count(s) > 0;
    };

    uint32_t cand = cursor_;
    if (cand < pool_min_ || cand + step > pool_max_) cand = pool_min_;

    uint32_t checked = 0;
    while (checked < span) {
        if (cand + step > pool_max_) {
            cand = pool_min_;
        }
        bool conflict = false;
        for (uint32_t s = cand; s < cand + step; ++s) {
            if (blocked(s)) {
                uint32_t jump = (s - cand) + 1;
                cand = s + 1;
                checked += jump;
                conflict = true;
                break;
            }
        }
        if (!conflict) {
            cursor_ = (cand + step < pool_max_) ? (cand + step) : pool_min_;
            auto& target = (kind == SlotPoolKind::PersistentStrip)
                               ? reserved_strip_
                               : (kind == SlotPoolKind::PersistentMeter ? reserved_meter_ : active_temp_);
            for (uint32_t s = cand; s < cand + step; ++s) {
                target.insert(s);
            }
            return cand;
        }
    }
    return std::nullopt;
}

void SlotAllocator::release(uint32_t base, uint32_t step, SlotPoolKind kind, bool safe) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& target = (kind == SlotPoolKind::PersistentStrip)
                       ? reserved_strip_
                       : (kind == SlotPoolKind::PersistentMeter ? reserved_meter_ : active_temp_);
    for (uint32_t s = base; s < base + step; ++s) {
        target.erase(s);
        if (!safe) {
            unsafe_slots_.insert(s);
        }
    }
}

void SlotAllocator::reset_for_new_epoch() {
    std::lock_guard<std::mutex> lk(mu_);
    reserved_strip_.clear();
    reserved_meter_.clear();
    active_temp_.clear();
    unsafe_slots_.clear();
    cursor_ = pool_min_;
}

size_t SlotAllocator::reserved_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return reserved_strip_.size() + reserved_meter_.size();
}

size_t SlotAllocator::active_temp_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_temp_.size();
}

size_t SlotAllocator::unsafe_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return unsafe_slots_.size();
}

bool SlotAllocator::is_occupied(uint32_t slot) const {
    std::lock_guard<std::mutex> lk(mu_);
    return reserved_strip_.count(slot) > 0 ||
           reserved_meter_.count(slot) > 0 ||
           active_temp_.count(slot) > 0 ||
           unsafe_slots_.count(slot) > 0;
}

}  // namespace opendof::core
