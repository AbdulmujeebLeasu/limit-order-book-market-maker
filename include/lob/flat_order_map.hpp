#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "lob/types.hpp"

namespace lob {

// Pre-allocated open-addressing flat hash map (OrderId -> Order*)
// using linear probing + backward-shift deletion (tombstone-free).
// Performs zero heap allocations after construction.
class FlatOrderMap {
public:
    explicit FlatOrderMap(size_t min_capacity = 2'097'152) {
        if (min_capacity < 16) {
            min_capacity = 16;
        }
        const size_t cap = std::bit_ceil(min_capacity);
        slots_.assign(cap, Slot{0, nullptr});
        mask_ = cap - 1;
        // Cap occupancy at 75% to keep probe chains short and guarantee at least one empty slot.
        max_size_ = (cap * 3) / 4;
    }

    FlatOrderMap(const FlatOrderMap&) = delete;
    FlatOrderMap& operator=(const FlatOrderMap&) = delete;
    FlatOrderMap(FlatOrderMap&&) = default;
    FlatOrderMap& operator=(FlatOrderMap&&) = default;

    void clear() noexcept {
        for (auto& s : slots_) {
            s.value = nullptr;
        }
        size_ = 0;
    }

    [[nodiscard]] inline bool insert(OrderId key, Order* value) noexcept {
        if (value == nullptr || size_ >= max_size_) {
            return false;
        }
        size_t idx = hash(key) & mask_;
        while (slots_[idx].value != nullptr) {
            if (slots_[idx].key == key) {
                return false;  // Duplicate order ID
            }
            idx = (idx + 1) & mask_;
        }
        slots_[idx].key = key;
        slots_[idx].value = value;
        ++size_;
        return true;
    }

    [[nodiscard]] inline Order* find(OrderId key) const noexcept {
        size_t idx = hash(key) & mask_;
        while (slots_[idx].value != nullptr) {
            if (slots_[idx].key == key) {
                return slots_[idx].value;
            }
            idx = (idx + 1) & mask_;
        }
        return nullptr;
    }

    inline Order* erase(OrderId key) noexcept {
        size_t idx = hash(key) & mask_;
        while (slots_[idx].value != nullptr) {
            if (slots_[idx].key == key) {
                Order* removed = slots_[idx].value;
                --size_;

                // Backward-shift deletion preserves probe invariants without tombstones.
                size_t hole = idx;
                size_t curr = (hole + 1) & mask_;
                while (slots_[curr].value != nullptr) {
                    const size_t natural = hash(slots_[curr].key) & mask_;
                    if (((curr - natural) & mask_) >= ((curr - hole) & mask_)) {
                        slots_[hole] = slots_[curr];
                        hole = curr;
                    }
                    curr = (curr + 1) & mask_;
                }
                slots_[hole].value = nullptr;
                return removed;
            }
            idx = (idx + 1) & mask_;
        }
        return nullptr;
    }

    [[nodiscard]] inline size_t size() const noexcept { return size_; }
    [[nodiscard]] inline size_t capacity() const noexcept { return slots_.size(); }
    [[nodiscard]] inline bool empty() const noexcept { return size_ == 0; }

private:
    struct Slot {
        OrderId key{0};
        Order* value{nullptr};
    };

    // SplitMix64 mixer: fast avalanche for sequential / timestamped order IDs.
    [[nodiscard]] static inline size_t hash(OrderId x) noexcept {
        x += 0x9e3779b97f4a7c15ULL;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return static_cast<size_t>(x ^ (x >> 31));
    }

    std::vector<Slot> slots_;
    size_t mask_{0};
    size_t size_{0};
    size_t max_size_{0};
};

}  // namespace lob
