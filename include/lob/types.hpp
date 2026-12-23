#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace lob {

using OrderId = uint64_t;
using PriceTicks = int64_t;
using Qty = uint64_t;
using Timestamp = uint64_t;

inline constexpr PriceTicks kInvalidPrice = std::numeric_limits<PriceTicks>::min();

enum class Side : uint8_t {
    Bid = 0,
    Ask = 1,
};

[[nodiscard]] inline constexpr Side opposite_side(Side s) noexcept {
    return (s == Side::Bid) ? Side::Ask : Side::Bid;
}

struct PriceLevel;

// Fixed-size, single-cache-line Order node for intrusive FIFO price-level queues.
// Uses integer ticks exclusively for price (never floating-point).
struct alignas(64) Order {
    OrderId order_id{0};
    PriceTicks price_ticks{0};
    Qty qty{0};
    Timestamp timestamp{0};
    Order* prev{nullptr};
    Order* next{nullptr};
    PriceLevel* level{nullptr};
    Side side{Side::Bid};
    bool active{false};
};

static_assert(sizeof(Order) == 64, "Order struct must fit in a single 64-byte cache line");
static_assert(alignof(Order) == 64, "Order struct must be 64-byte aligned");

struct PriceLevel {
    PriceTicks price_ticks{0};
    Qty total_qty{0};
    uint32_t order_count{0};
    bool is_overflow{false};
    Order* head{nullptr};
    Order* tail{nullptr};

    [[nodiscard]] inline bool empty() const noexcept { return head == nullptr; }

    inline void push_back(Order* order) noexcept {
        order->prev = tail;
        order->next = nullptr;
        order->level = this;
        if (tail != nullptr) {
            tail->next = order;
        } else {
            head = order;
        }
        tail = order;
        total_qty += order->qty;
        ++order_count;
    }

    inline void remove(Order* order) noexcept {
        if (order->prev != nullptr) {
            order->prev->next = order->next;
        } else {
            head = order->next;
        }
        if (order->next != nullptr) {
            order->next->prev = order->prev;
        } else {
            tail = order->prev;
        }
        order->prev = nullptr;
        order->next = nullptr;
        order->level = nullptr;
        total_qty -= order->qty;
        --order_count;
    }
};

struct Trade {
    OrderId resting_order_id{0};
    OrderId aggressor_order_id{0};
    PriceTicks price_ticks{0};
    Qty qty{0};
    Timestamp timestamp{0};
    Side aggressor_side{Side::Bid};
};

struct LevelSnapshot {
    PriceTicks price_ticks{kInvalidPrice};
    Qty total_qty{0};
    uint32_t order_count{0};
};

struct TopOfBook {
    PriceTicks best_bid{kInvalidPrice};
    Qty best_bid_qty{0};
    PriceTicks best_ask{kInvalidPrice};
    Qty best_ask_qty{0};

    [[nodiscard]] inline bool has_bid() const noexcept { return best_bid != kInvalidPrice; }
    [[nodiscard]] inline bool has_ask() const noexcept { return best_ask != kInvalidPrice; }
    [[nodiscard]] inline bool has_both() const noexcept { return has_bid() && has_ask(); }
    [[nodiscard]] inline PriceTicks spread_ticks() const noexcept {
        return has_both() ? (best_ask - best_bid) : kInvalidPrice;
    }
};

struct OrderResult {
    bool accepted{false};
    bool rested{false};
    Qty filled_qty{0};
    Qty remaining_qty{0};
    uint32_t trade_count{0};
};

struct OrderBookConfig {
    // Slab allocator capacity (pre-allocated Order slots; sized to stay L3-cache resident).
    size_t max_orders{131'072};
    // Flat open-addressing hash map capacity (rounded up to power of two, keep load <= 0.5).
    size_t order_map_capacity{262'144};
    // Flat direct-indexed tick ladder bounds and stride (stride=1 for unit ticks, 100 for $0.01 LOBSTER ticks).
    PriceTicks ladder_min_tick{0};
    size_t ladder_size{65'536};
    PriceTicks ladder_tick_stride{1};
};

}  // namespace lob
