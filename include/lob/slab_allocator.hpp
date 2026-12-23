#pragma once

#include <cstddef>
#include <stdexcept>
#include <vector>

#include "lob/types.hpp"

namespace lob {

// Pre-allocated contiguous slab allocator with an intrusive free-list.
// Guarantees zero heap allocations (new/malloc) on the matching hot path.
class OrderSlabAllocator {
public:
    explicit OrderSlabAllocator(size_t capacity) : pool_(capacity) {
        if (capacity == 0) {
            throw std::invalid_argument("OrderSlabAllocator capacity must be > 0");
        }
        reset();
    }

    OrderSlabAllocator(const OrderSlabAllocator&) = delete;
    OrderSlabAllocator& operator=(const OrderSlabAllocator&) = delete;
    OrderSlabAllocator(OrderSlabAllocator&&) = default;
    OrderSlabAllocator& operator=(OrderSlabAllocator&&) = default;

    void reset() noexcept {
        const size_t n = pool_.size();
        for (size_t i = 0; i + 1 < n; ++i) {
            pool_[i].active = false;
            pool_[i].prev = nullptr;
            pool_[i].level = nullptr;
            pool_[i].next = &pool_[i + 1];
        }
        pool_[n - 1].active = false;
        pool_[n - 1].prev = nullptr;
        pool_[n - 1].level = nullptr;
        pool_[n - 1].next = nullptr;

        free_head_ = &pool_[0];
        in_use_ = 0;
        peak_in_use_ = 0;
    }

    [[nodiscard]] inline Order* allocate() noexcept {
        Order* node = free_head_;
        if (node == nullptr) {
            return nullptr;
        }
        free_head_ = node->next;
        node->next = nullptr;
        node->prev = nullptr;
        node->level = nullptr;
        node->active = true;
        ++in_use_;
        if (in_use_ > peak_in_use_) {
            peak_in_use_ = in_use_;
        }
        return node;
    }

    inline void deallocate(Order* node) noexcept {
        if (node == nullptr) {
            return;
        }
        node->active = false;
        node->prev = nullptr;
        node->level = nullptr;
        node->qty = 0;
        node->next = free_head_;
        free_head_ = node;
        --in_use_;
    }

    [[nodiscard]] inline size_t capacity() const noexcept { return pool_.size(); }
    [[nodiscard]] inline size_t in_use() const noexcept { return in_use_; }
    [[nodiscard]] inline size_t available() const noexcept { return pool_.size() - in_use_; }
    [[nodiscard]] inline size_t peak_in_use() const noexcept { return peak_in_use_; }

private:
    std::vector<Order> pool_;
    Order* free_head_{nullptr};
    size_t in_use_{0};
    size_t peak_in_use_{0};
};

}  // namespace lob
