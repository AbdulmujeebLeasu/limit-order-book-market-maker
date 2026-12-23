#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <vector>

#include "lob/flat_order_map.hpp"
#include "lob/slab_allocator.hpp"
#include "lob/types.hpp"

namespace lob {

// High-performance C++20 Limit Order Book matching engine.
// - Fixed-size 64-byte cache-aligned Order structs with integer ticks (never double).
// - Pre-allocated slab allocator + pre-allocated open-addressing flat hash map:
//   zero heap allocations on the hot path.
// - Direct-indexed flat tick ladder with 2-level C++20 bitset for O(1) level lookup
//   and O(1) best bid/ask updates, backed by an overflow map for out-of-range ticks.
// - Intrusive doubly-linked FIFO queues per price level for strict price-time priority.
class OrderBook {
public:
    explicit OrderBook(const OrderBookConfig& config = OrderBookConfig{});

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;

    // Resets all resting orders, price levels, and statistics without reallocating.
    void clear() noexcept;

    // Adds a limit order: aggressively matches any crossing opposite levels in FIFO
    // price-time priority, then rests any remaining quantity at `price_ticks`.
    OrderResult add_limit(OrderId order_id,
                          Side side,
                          PriceTicks price_ticks,
                          Qty qty,
                          Timestamp timestamp,
                          std::vector<Trade>* trades_out = nullptr);

    // Adds a market order (IOC): sweeps opposite levels in FIFO price-time priority
    // until filled or opposite side is exhausted. Unfilled quantity never rests.
    OrderResult add_market(OrderId order_id,
                           Side side,
                           Qty qty,
                           Timestamp timestamp,
                           std::vector<Trade>* trades_out = nullptr);

    // Cancels a resting order by ID in O(1). Returns false if order_id is not found.
    bool cancel(OrderId order_id) noexcept;

    // Reduces a resting order's quantity in place without losing FIFO time priority.
    // If cancel_qty >= order->qty, cancels the order completely.
    bool reduce(OrderId order_id, Qty cancel_qty) noexcept;

    // Modifies an existing resting order:
    // - Same price & decreased/unchanged qty: updates in place, preserving FIFO priority.
    // - Increased qty or changed price: loses FIFO priority (cancels and re-submits as
    //   a new limit order at `new_price` / `new_qty` with `timestamp`, matching if crossing).
    // - new_qty == 0: cancels the order.
    OrderResult modify(OrderId order_id,
                       PriceTicks new_price,
                       Qty new_qty,
                       Timestamp timestamp,
                       std::vector<Trade>* trades_out = nullptr);

    // Executes `exec_qty` shares directly against a specific resting order (used by
    // Level 3 historical feed replay such as LOBSTER event type 4).
    bool execute_resting(OrderId order_id,
                         Qty exec_qty,
                         Timestamp timestamp,
                         std::vector<Trade>* trades_out = nullptr);

    // Inserts a resting order directly without crossing checks (used for initial book
    // seeding from historical snapshots).
    bool seed_resting_order(OrderId order_id,
                            Side side,
                            PriceTicks price_ticks,
                            Qty qty,
                            Timestamp timestamp);

    // Removes all resting orders at a specific price level (used when evicting levels
    // pushed past a truncated market-data depth horizon such as LOBSTER L10).
    size_t cancel_price_level(Side side, PriceTicks price_ticks) noexcept;

    // Queries
    [[nodiscard]] TopOfBook top_of_book() const noexcept;
    [[nodiscard]] PriceTicks best_bid() const noexcept;
    [[nodiscard]] PriceTicks best_ask() const noexcept;
    [[nodiscard]] Qty best_bid_qty() const noexcept;
    [[nodiscard]] Qty best_ask_qty() const noexcept;
    [[nodiscard]] Qty volume_at_price(Side side, PriceTicks price_ticks) const noexcept;
    [[nodiscard]] const Order* find_order(OrderId order_id) const noexcept;

    // Populates `out` with up to `depth` best price levels for `side`.
    void top_levels(Side side, size_t depth, std::vector<LevelSnapshot>& out) const;

    // Multi-level Order Book Imbalance (OBI) in [-1, 1] across top `depth` levels.
    // Weighted by exponential decay w_k = exp(-decay * k).
    [[nodiscard]] double order_book_imbalance(size_t depth = 5, double decay = 0.5) const noexcept;

    // Volume-weighted micro-price at top of book (in ticks as double).
    // Returns 0.0 if either side is empty.
    [[nodiscard]] double micro_price_ticks() const noexcept;

    // Diagnostics & counters
    [[nodiscard]] size_t active_order_count() const noexcept { return order_map_.size(); }
    [[nodiscard]] size_t slab_in_use() const noexcept { return allocator_.in_use(); }
    [[nodiscard]] size_t slab_peak_in_use() const noexcept { return allocator_.peak_in_use(); }
    [[nodiscard]] size_t slab_capacity() const noexcept { return allocator_.capacity(); }
    [[nodiscard]] uint64_t total_trades() const noexcept { return total_trades_; }
    [[nodiscard]] Qty total_volume_traded() const noexcept { return total_volume_traded_; }
    [[nodiscard]] const OrderBookConfig& config() const noexcept { return config_; }

    // Exhaustive structural & accounting invariant verifier (for unit tests).
    [[nodiscard]] bool validate_invariants() const;

private:
    static constexpr size_t kNoIndex = std::numeric_limits<size_t>::max();

    struct LadderSide {
        std::vector<PriceLevel> levels;
        std::vector<uint64_t> leaf_bits;
        std::vector<uint64_t> summary_bits;
        size_t best_idx{kNoIndex};

        void init(PriceTicks min_tick, size_t size, PriceTicks stride);
        void reset() noexcept;
        void set_bit(size_t idx) noexcept;
        void clear_bit(size_t idx) noexcept;
        [[nodiscard]] size_t find_highest_bit() const noexcept;
        [[nodiscard]] size_t find_lowest_bit() const noexcept;
        [[nodiscard]] size_t find_prev_bit(size_t idx) const noexcept;
        [[nodiscard]] size_t find_next_bit(size_t idx) const noexcept;
    };

    [[nodiscard]] inline bool in_ladder(PriceTicks price) const noexcept {
        if (price < config_.ladder_min_tick) {
            return false;
        }
        const PriceTicks diff = price - config_.ladder_min_tick;
        if (config_.ladder_tick_stride == 1) {
            return static_cast<size_t>(diff) < config_.ladder_size;
        }
        if (diff % config_.ladder_tick_stride != 0) {
            return false;
        }
        return static_cast<size_t>(diff / config_.ladder_tick_stride) < config_.ladder_size;
    }

    [[nodiscard]] inline size_t price_to_index(PriceTicks price) const noexcept {
        const PriceTicks diff = price - config_.ladder_min_tick;
        return (config_.ladder_tick_stride == 1)
                   ? static_cast<size_t>(diff)
                   : static_cast<size_t>(diff / config_.ladder_tick_stride);
    }

    [[nodiscard]] inline PriceTicks index_to_price(size_t idx) const noexcept {
        return config_.ladder_min_tick +
               static_cast<PriceTicks>(idx) * config_.ladder_tick_stride;
    }

    PriceLevel* get_or_create_level(Side side, PriceTicks price);
    PriceLevel* find_best_level(Side side) noexcept;
    const PriceLevel* find_best_level(Side side) const noexcept;
    void on_level_emptied(Side side, PriceLevel* level) noexcept;
    void unlink_and_free(Order* order) noexcept;

    void match_against_opposite(OrderId aggressor_id,
                                Side aggressor_side,
                                PriceTicks limit_price,
                                bool is_market,
                                Qty& remaining_qty,
                                Timestamp timestamp,
                                OrderResult& result,
                                std::vector<Trade>* trades_out);

    OrderBookConfig config_;
    OrderSlabAllocator allocator_;
    FlatOrderMap order_map_;

    LadderSide bid_ladder_;
    LadderSide ask_ladder_;

    // Overflow maps only touched if a price lies outside [ladder_min_tick, max_tick) or off-stride.
    std::map<PriceTicks, PriceLevel, std::greater<PriceTicks>> bid_overflow_;
    std::map<PriceTicks, PriceLevel, std::less<PriceTicks>> ask_overflow_;

    uint64_t total_trades_{0};
    Qty total_volume_traded_{0};
};

}  // namespace lob
