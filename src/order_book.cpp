#include "lob/order_book.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace lob {

void OrderBook::LadderSide::init(PriceTicks min_tick, size_t size, PriceTicks stride) {
    levels.resize(size);
    for (size_t i = 0; i < size; ++i) {
        levels[i].price_ticks = min_tick + static_cast<PriceTicks>(i) * stride;
        levels[i].total_qty = 0;
        levels[i].order_count = 0;
        levels[i].is_overflow = false;
        levels[i].head = nullptr;
        levels[i].tail = nullptr;
    }
    const size_t num_leaves = (size + 63) / 64;
    const size_t num_summary = (num_leaves + 63) / 64;
    leaf_bits.assign(num_leaves, 0ULL);
    summary_bits.assign(num_summary, 0ULL);
    best_idx = kNoIndex;
}

void OrderBook::LadderSide::reset() noexcept {
    // Only touch active levels via the bitset for O(active_levels) reset!
    for (size_t s = 0; s < summary_bits.size(); ++s) {
        uint64_t sw = summary_bits[s];
        while (sw != 0ULL) {
            const unsigned lbit = static_cast<unsigned>(std::countr_zero(sw));
            const size_t leaf = (s << 6) | lbit;
            uint64_t lw = leaf_bits[leaf];
            while (lw != 0ULL) {
                const unsigned bit = static_cast<unsigned>(std::countr_zero(lw));
                const size_t idx = (leaf << 6) | bit;
                auto& lvl = levels[idx];
                lvl.total_qty = 0;
                lvl.order_count = 0;
                lvl.head = nullptr;
                lvl.tail = nullptr;
                lw &= (lw - 1ULL);
            }
            leaf_bits[leaf] = 0ULL;
            sw &= (sw - 1ULL);
        }
        summary_bits[s] = 0ULL;
    }
    best_idx = kNoIndex;
}

void OrderBook::LadderSide::set_bit(size_t idx) noexcept {
    const size_t leaf = idx >> 6;
    leaf_bits[leaf] |= (1ULL << (idx & 63));
    summary_bits[leaf >> 6] |= (1ULL << (leaf & 63));
}

void OrderBook::LadderSide::clear_bit(size_t idx) noexcept {
    const size_t leaf = idx >> 6;
    leaf_bits[leaf] &= ~(1ULL << (idx & 63));
    if (leaf_bits[leaf] == 0ULL) {
        summary_bits[leaf >> 6] &= ~(1ULL << (leaf & 63));
    }
}

size_t OrderBook::LadderSide::find_highest_bit() const noexcept {
    for (size_t s = summary_bits.size(); s > 0; --s) {
        const uint64_t sw = summary_bits[s - 1];
        if (sw != 0ULL) {
            const unsigned lbit = 63U - static_cast<unsigned>(std::countl_zero(sw));
            const size_t leaf = ((s - 1) << 6) | lbit;
            const unsigned bit = 63U - static_cast<unsigned>(std::countl_zero(leaf_bits[leaf]));
            return (leaf << 6) | bit;
        }
    }
    return kNoIndex;
}

size_t OrderBook::LadderSide::find_lowest_bit() const noexcept {
    for (size_t s = 0; s < summary_bits.size(); ++s) {
        const uint64_t sw = summary_bits[s];
        if (sw != 0ULL) {
            const unsigned lbit = static_cast<unsigned>(std::countr_zero(sw));
            const size_t leaf = (s << 6) | lbit;
            const unsigned bit = static_cast<unsigned>(std::countr_zero(leaf_bits[leaf]));
            return (leaf << 6) | bit;
        }
    }
    return kNoIndex;
}

size_t OrderBook::LadderSide::find_prev_bit(size_t idx) const noexcept {
    if (idx == 0) {
        return kNoIndex;
    }
    const size_t pos = idx - 1;
    const size_t leaf = pos >> 6;
    const unsigned bit = static_cast<unsigned>(pos & 63);
    const uint64_t mask = (bit == 63U) ? ~0ULL : ((1ULL << (bit + 1U)) - 1ULL);
    const uint64_t w = leaf_bits[leaf] & mask;
    if (w != 0ULL) {
        return (leaf << 6) | (63U - static_cast<unsigned>(std::countl_zero(w)));
    }

    size_t s = leaf >> 6;
    const unsigned lbit = static_cast<unsigned>(leaf & 63);
    if (lbit > 0U) {
        const uint64_t smask = (1ULL << lbit) - 1ULL;
        const uint64_t sw = summary_bits[s] & smask;
        if (sw != 0ULL) {
            const size_t prev_leaf = (s << 6) | (63U - static_cast<unsigned>(std::countl_zero(sw)));
            return (prev_leaf << 6) |
                   (63U - static_cast<unsigned>(std::countl_zero(leaf_bits[prev_leaf])));
        }
    }

    while (s > 0) {
        --s;
        const uint64_t sw = summary_bits[s];
        if (sw != 0ULL) {
            const size_t prev_leaf = (s << 6) | (63U - static_cast<unsigned>(std::countl_zero(sw)));
            return (prev_leaf << 6) |
                   (63U - static_cast<unsigned>(std::countl_zero(leaf_bits[prev_leaf])));
        }
    }
    return kNoIndex;
}

size_t OrderBook::LadderSide::find_next_bit(size_t idx) const noexcept {
    const size_t pos = idx + 1;
    if (pos >= levels.size()) {
        return kNoIndex;
    }
    const size_t leaf = pos >> 6;
    const unsigned bit = static_cast<unsigned>(pos & 63);
    const uint64_t mask = (~0ULL) << bit;
    const uint64_t w = leaf_bits[leaf] & mask;
    if (w != 0ULL) {
        return (leaf << 6) | static_cast<unsigned>(std::countr_zero(w));
    }

    size_t s = leaf >> 6;
    const unsigned lbit = static_cast<unsigned>(leaf & 63);
    if (lbit < 63U) {
        const uint64_t smask = (~0ULL) << (lbit + 1U);
        const uint64_t sw = summary_bits[s] & smask;
        if (sw != 0ULL) {
            const size_t next_leaf = (s << 6) | static_cast<unsigned>(std::countr_zero(sw));
            return (next_leaf << 6) | static_cast<unsigned>(std::countr_zero(leaf_bits[next_leaf]));
        }
    }

    for (++s; s < summary_bits.size(); ++s) {
        const uint64_t sw = summary_bits[s];
        if (sw != 0ULL) {
            const size_t next_leaf = (s << 6) | static_cast<unsigned>(std::countr_zero(sw));
            return (next_leaf << 6) | static_cast<unsigned>(std::countr_zero(leaf_bits[next_leaf]));
        }
    }
    return kNoIndex;
}

OrderBook::OrderBook(const OrderBookConfig& config)
    : config_(config),
      allocator_(config.max_orders),
      order_map_(std::max(config.order_map_capacity, config.max_orders * 2)) {
    if (config_.ladder_tick_stride <= 0) {
        throw std::invalid_argument("OrderBookConfig::ladder_tick_stride must be > 0");
    }
    if (config_.ladder_size == 0) {
        throw std::invalid_argument("OrderBookConfig::ladder_size must be > 0");
    }
    bid_ladder_.init(config_.ladder_min_tick, config_.ladder_size, config_.ladder_tick_stride);
    ask_ladder_.init(config_.ladder_min_tick, config_.ladder_size, config_.ladder_tick_stride);
}

void OrderBook::clear() noexcept {
    bid_ladder_.reset();
    ask_ladder_.reset();
    bid_overflow_.clear();
    ask_overflow_.clear();
    order_map_.clear();
    allocator_.reset();
    total_trades_ = 0;
    total_volume_traded_ = 0;
}

PriceLevel* OrderBook::get_or_create_level(Side side, PriceTicks price) {
    if (in_ladder(price)) {
        const size_t idx = price_to_index(price);
        LadderSide& ladder = (side == Side::Bid) ? bid_ladder_ : ask_ladder_;
        PriceLevel& lvl = ladder.levels[idx];
        if (lvl.empty()) {
            ladder.set_bit(idx);
            if (side == Side::Bid) {
                if (ladder.best_idx == kNoIndex || idx > ladder.best_idx) {
                    ladder.best_idx = idx;
                }
            } else {
                if (ladder.best_idx == kNoIndex || idx < ladder.best_idx) {
                    ladder.best_idx = idx;
                }
            }
        }
        return &lvl;
    }

    if (side == Side::Bid) {
        auto [it, inserted] = bid_overflow_.try_emplace(price);
        if (inserted) {
            it->second.price_ticks = price;
            it->second.is_overflow = true;
        }
        return &it->second;
    } else {
        auto [it, inserted] = ask_overflow_.try_emplace(price);
        if (inserted) {
            it->second.price_ticks = price;
            it->second.is_overflow = true;
        }
        return &it->second;
    }
}

PriceLevel* OrderBook::find_best_level(Side side) noexcept {
    if (side == Side::Bid) {
        PriceLevel* ladder_best =
            (bid_ladder_.best_idx != kNoIndex) ? &bid_ladder_.levels[bid_ladder_.best_idx] : nullptr;
        PriceLevel* ov_best = bid_overflow_.empty() ? nullptr : &bid_overflow_.begin()->second;
        if (ladder_best == nullptr) return ov_best;
        if (ov_best == nullptr) return ladder_best;
        return (ladder_best->price_ticks >= ov_best->price_ticks) ? ladder_best : ov_best;
    } else {
        PriceLevel* ladder_best =
            (ask_ladder_.best_idx != kNoIndex) ? &ask_ladder_.levels[ask_ladder_.best_idx] : nullptr;
        PriceLevel* ov_best = ask_overflow_.empty() ? nullptr : &ask_overflow_.begin()->second;
        if (ladder_best == nullptr) return ov_best;
        if (ov_best == nullptr) return ladder_best;
        return (ladder_best->price_ticks <= ov_best->price_ticks) ? ladder_best : ov_best;
    }
}

const PriceLevel* OrderBook::find_best_level(Side side) const noexcept {
    return const_cast<OrderBook*>(this)->find_best_level(side);
}

void OrderBook::on_level_emptied(Side side, PriceLevel* level) noexcept {
    if (!level->is_overflow) {
        const size_t idx = price_to_index(level->price_ticks);
        LadderSide& ladder = (side == Side::Bid) ? bid_ladder_ : ask_ladder_;
        ladder.clear_bit(idx);
        if (ladder.best_idx == idx) {
            ladder.best_idx =
                (side == Side::Bid) ? ladder.find_highest_bit() : ladder.find_lowest_bit();
        }
    } else {
        if (side == Side::Bid) {
            bid_overflow_.erase(level->price_ticks);
        } else {
            ask_overflow_.erase(level->price_ticks);
        }
    }
}

void OrderBook::unlink_and_free(Order* order) noexcept {
    PriceLevel* level = order->level;
    const Side side = order->side;
    level->remove(order);
    if (level->empty()) {
        on_level_emptied(side, level);
    }
    allocator_.deallocate(order);
}

void OrderBook::match_against_opposite(OrderId aggressor_id,
                                       Side aggressor_side,
                                       PriceTicks limit_price,
                                       bool is_market,
                                       Qty& remaining_qty,
                                       Timestamp timestamp,
                                       OrderResult& result,
                                       std::vector<Trade>* trades_out) {
    const Side opp_side = opposite_side(aggressor_side);

    while (remaining_qty > 0) {
        PriceLevel* best_opp = find_best_level(opp_side);
        if (best_opp == nullptr) {
            break;
        }

        if (!is_market) {
            const bool crosses = (aggressor_side == Side::Bid)
                                     ? (best_opp->price_ticks <= limit_price)
                                     : (best_opp->price_ticks >= limit_price);
            if (!crosses) {
                break;
            }
        }

        // Sweep FIFO queue at this price level
        while (remaining_qty > 0 && !best_opp->empty()) {
            Order* resting = best_opp->head;
            const Qty fill_qty = std::min(remaining_qty, resting->qty);

            if (trades_out != nullptr) {
                trades_out->push_back(Trade{
                    resting->order_id,
                    aggressor_id,
                    resting->price_ticks,
                    fill_qty,
                    timestamp,
                    aggressor_side,
                });
            }

            remaining_qty -= fill_qty;
            result.filled_qty += fill_qty;
            ++result.trade_count;
            ++total_trades_;
            total_volume_traded_ += fill_qty;

            if (fill_qty == resting->qty) {
                order_map_.erase(resting->order_id);
                best_opp->remove(resting);
                allocator_.deallocate(resting);
            } else {
                resting->qty -= fill_qty;
                best_opp->total_qty -= fill_qty;
            }
        }

        if (best_opp->empty()) {
            on_level_emptied(opp_side, best_opp);
        }
    }
}

OrderResult OrderBook::add_limit(OrderId order_id,
                                 Side side,
                                 PriceTicks price_ticks,
                                 Qty qty,
                                 Timestamp timestamp,
                                 std::vector<Trade>* trades_out) {
    OrderResult result{};
    if (qty == 0 || order_map_.find(order_id) != nullptr) {
        result.remaining_qty = qty;
        return result;
    }

    result.accepted = true;
    Qty remaining = qty;

    match_against_opposite(order_id, side, price_ticks, false, remaining, timestamp, result,
                           trades_out);

    result.remaining_qty = remaining;
    if (remaining > 0) {
        Order* node = allocator_.allocate();
        if (node == nullptr) {
            // Slab exhausted: leave executed portion valid, cannot rest remainder.
            result.rested = false;
            return result;
        }
        node->order_id = order_id;
        node->price_ticks = price_ticks;
        node->qty = remaining;
        node->timestamp = timestamp;
        node->side = side;

        if (!order_map_.insert(order_id, node)) {
            allocator_.deallocate(node);
            result.rested = false;
            return result;
        }

        PriceLevel* level = get_or_create_level(side, price_ticks);
        level->push_back(node);
        result.rested = true;
    }

    return result;
}

OrderResult OrderBook::add_market(OrderId order_id,
                                  Side side,
                                  Qty qty,
                                  Timestamp timestamp,
                                  std::vector<Trade>* trades_out) {
    OrderResult result{};
    if (qty == 0) {
        return result;
    }

    result.accepted = true;
    Qty remaining = qty;

    match_against_opposite(order_id, side, 0, true, remaining, timestamp, result, trades_out);

    result.remaining_qty = remaining;
    result.rested = false;
    return result;
}

bool OrderBook::cancel(OrderId order_id) noexcept {
    Order* order = order_map_.erase(order_id);
    if (order == nullptr) {
        return false;
    }
    unlink_and_free(order);
    return true;
}

bool OrderBook::reduce(OrderId order_id, Qty cancel_qty) noexcept {
    if (cancel_qty == 0) {
        return false;
    }
    Order* order = order_map_.find(order_id);
    if (order == nullptr) {
        return false;
    }
    if (cancel_qty >= order->qty) {
        order_map_.erase(order_id);
        unlink_and_free(order);
        return true;
    }
    // Quantity decrease in place preserves FIFO priority.
    order->qty -= cancel_qty;
    order->level->total_qty -= cancel_qty;
    return true;
}

OrderResult OrderBook::modify(OrderId order_id,
                              PriceTicks new_price,
                              Qty new_qty,
                              Timestamp timestamp,
                              std::vector<Trade>* trades_out) {
    OrderResult result{};
    Order* order = order_map_.find(order_id);
    if (order == nullptr) {
        return result;
    }

    if (new_qty == 0) {
        cancel(order_id);
        result.accepted = true;
        return result;
    }

    // Same price and non-increasing quantity: preserve FIFO time priority in O(1).
    if (new_price == order->price_ticks && new_qty <= order->qty) {
        const Qty diff = order->qty - new_qty;
        order->qty = new_qty;
        order->level->total_qty -= diff;
        result.accepted = true;
        result.rested = true;
        result.remaining_qty = new_qty;
        return result;
    }

    // Quantity increase OR price change: lose time priority -> cancel & re-submit.
    const Side side = order->side;
    cancel(order_id);
    return add_limit(order_id, side, new_price, new_qty, timestamp, trades_out);
}

bool OrderBook::execute_resting(OrderId order_id,
                                Qty exec_qty,
                                Timestamp timestamp,
                                std::vector<Trade>* trades_out) {
    if (exec_qty == 0) {
        return false;
    }
    Order* resting = order_map_.find(order_id);
    if (resting == nullptr) {
        return false;
    }

    const Qty fill = std::min(exec_qty, resting->qty);
    if (trades_out != nullptr) {
        trades_out->push_back(Trade{
            resting->order_id,
            0,
            resting->price_ticks,
            fill,
            timestamp,
            opposite_side(resting->side),
        });
    }

    ++total_trades_;
    total_volume_traded_ += fill;

    if (fill == resting->qty) {
        order_map_.erase(order_id);
        unlink_and_free(resting);
    } else {
        resting->qty -= fill;
        resting->level->total_qty -= fill;
    }
    return true;
}

bool OrderBook::seed_resting_order(OrderId order_id,
                                   Side side,
                                   PriceTicks price_ticks,
                                   Qty qty,
                                   Timestamp timestamp) {
    if (qty == 0 || order_map_.find(order_id) != nullptr) {
        return false;
    }
    Order* node = allocator_.allocate();
    if (node == nullptr) {
        return false;
    }
    node->order_id = order_id;
    node->price_ticks = price_ticks;
    node->qty = qty;
    node->timestamp = timestamp;
    node->side = side;

    if (!order_map_.insert(order_id, node)) {
        allocator_.deallocate(node);
        return false;
    }
    PriceLevel* level = get_or_create_level(side, price_ticks);
    level->push_back(node);
    return true;
}

size_t OrderBook::cancel_price_level(Side side, PriceTicks price_ticks) noexcept {
    PriceLevel* level = nullptr;
    if (in_ladder(price_ticks)) {
        const size_t idx = price_to_index(price_ticks);
        LadderSide& ladder = (side == Side::Bid) ? bid_ladder_ : ask_ladder_;
        if (!ladder.levels[idx].empty()) {
            level = &ladder.levels[idx];
        }
    } else if (side == Side::Bid) {
        auto it = bid_overflow_.find(price_ticks);
        if (it != bid_overflow_.end()) level = &it->second;
    } else {
        auto it = ask_overflow_.find(price_ticks);
        if (it != ask_overflow_.end()) level = &it->second;
    }

    if (level == nullptr || level->empty()) {
        return 0;
    }

    size_t removed = 0;
    Order* curr = level->head;
    while (curr != nullptr) {
        Order* nxt = curr->next;
        order_map_.erase(curr->order_id);
        level->remove(curr);
        allocator_.deallocate(curr);
        ++removed;
        curr = nxt;
    }
    on_level_emptied(side, level);
    return removed;
}

TopOfBook OrderBook::top_of_book() const noexcept {
    TopOfBook tob{};
    if (const PriceLevel* b = find_best_level(Side::Bid); b != nullptr) {
        tob.best_bid = b->price_ticks;
        tob.best_bid_qty = b->total_qty;
    }
    if (const PriceLevel* a = find_best_level(Side::Ask); a != nullptr) {
        tob.best_ask = a->price_ticks;
        tob.best_ask_qty = a->total_qty;
    }
    return tob;
}

PriceTicks OrderBook::best_bid() const noexcept {
    const PriceLevel* b = find_best_level(Side::Bid);
    return b ? b->price_ticks : kInvalidPrice;
}

PriceTicks OrderBook::best_ask() const noexcept {
    const PriceLevel* a = find_best_level(Side::Ask);
    return a ? a->price_ticks : kInvalidPrice;
}

Qty OrderBook::best_bid_qty() const noexcept {
    const PriceLevel* b = find_best_level(Side::Bid);
    return b ? b->total_qty : 0;
}

Qty OrderBook::best_ask_qty() const noexcept {
    const PriceLevel* a = find_best_level(Side::Ask);
    return a ? a->total_qty : 0;
}

Qty OrderBook::volume_at_price(Side side, PriceTicks price_ticks) const noexcept {
    if (in_ladder(price_ticks)) {
        const size_t idx = price_to_index(price_ticks);
        const LadderSide& ladder = (side == Side::Bid) ? bid_ladder_ : ask_ladder_;
        return ladder.levels[idx].total_qty;
    }
    if (side == Side::Bid) {
        auto it = bid_overflow_.find(price_ticks);
        return (it != bid_overflow_.end()) ? it->second.total_qty : 0;
    } else {
        auto it = ask_overflow_.find(price_ticks);
        return (it != ask_overflow_.end()) ? it->second.total_qty : 0;
    }
}

const Order* OrderBook::find_order(OrderId order_id) const noexcept {
    return order_map_.find(order_id);
}

void OrderBook::top_levels(Side side, size_t depth, std::vector<LevelSnapshot>& out) const {
    out.clear();
    if (depth == 0) {
        return;
    }

    if (side == Side::Bid) {
        size_t l_idx = bid_ladder_.best_idx;
        auto ov_it = bid_overflow_.begin();
        while (out.size() < depth && (l_idx != kNoIndex || ov_it != bid_overflow_.end())) {
            bool take_ladder = false;
            if (ov_it == bid_overflow_.end()) {
                take_ladder = true;
            } else if (l_idx != kNoIndex &&
                       bid_ladder_.levels[l_idx].price_ticks >= ov_it->first) {
                take_ladder = true;
            }

            if (take_ladder) {
                const auto& lvl = bid_ladder_.levels[l_idx];
                out.push_back(LevelSnapshot{lvl.price_ticks, lvl.total_qty, lvl.order_count});
                l_idx = bid_ladder_.find_prev_bit(l_idx);
            } else {
                const auto& lvl = ov_it->second;
                out.push_back(LevelSnapshot{lvl.price_ticks, lvl.total_qty, lvl.order_count});
                ++ov_it;
            }
        }
    } else {
        size_t l_idx = ask_ladder_.best_idx;
        auto ov_it = ask_overflow_.begin();
        while (out.size() < depth && (l_idx != kNoIndex || ov_it != ask_overflow_.end())) {
            bool take_ladder = false;
            if (ov_it == ask_overflow_.end()) {
                take_ladder = true;
            } else if (l_idx != kNoIndex &&
                       ask_ladder_.levels[l_idx].price_ticks <= ov_it->first) {
                take_ladder = true;
            }

            if (take_ladder) {
                const auto& lvl = ask_ladder_.levels[l_idx];
                out.push_back(LevelSnapshot{lvl.price_ticks, lvl.total_qty, lvl.order_count});
                l_idx = ask_ladder_.find_next_bit(l_idx);
            } else {
                const auto& lvl = ov_it->second;
                out.push_back(LevelSnapshot{lvl.price_ticks, lvl.total_qty, lvl.order_count});
                ++ov_it;
            }
        }
    }
}

double OrderBook::order_book_imbalance(size_t depth, double decay) const noexcept {
    if (depth == 0) {
        return 0.0;
    }
    std::vector<LevelSnapshot> bids;
    std::vector<LevelSnapshot> asks;
    bids.reserve(depth);
    asks.reserve(depth);
    top_levels(Side::Bid, depth, bids);
    top_levels(Side::Ask, depth, asks);

    double weighted_bid = 0.0;
    double weighted_ask = 0.0;
    for (size_t i = 0; i < bids.size(); ++i) {
        weighted_bid += std::exp(-decay * static_cast<double>(i)) * static_cast<double>(bids[i].total_qty);
    }
    for (size_t i = 0; i < asks.size(); ++i) {
        weighted_ask += std::exp(-decay * static_cast<double>(i)) * static_cast<double>(asks[i].total_qty);
    }
    const double denom = weighted_bid + weighted_ask;
    if (denom <= 0.0) {
        return 0.0;
    }
    return (weighted_bid - weighted_ask) / denom;
}

double OrderBook::micro_price_ticks() const noexcept {
    const TopOfBook tob = top_of_book();
    if (!tob.has_both()) {
        return 0.0;
    }
    const double vb = static_cast<double>(tob.best_bid_qty);
    const double va = static_cast<double>(tob.best_ask_qty);
    const double denom = vb + va;
    if (denom <= 0.0) {
        return 0.5 * (static_cast<double>(tob.best_bid) + static_cast<double>(tob.best_ask));
    }
    return (static_cast<double>(tob.best_ask) * vb + static_cast<double>(tob.best_bid) * va) / denom;
}

bool OrderBook::validate_invariants() const {
    const TopOfBook tob = top_of_book();
    if (tob.has_both() && tob.best_bid >= tob.best_ask) {
        return false;  // Crossed or locked book invariant violated
    }

    size_t counted_orders = 0;

    auto verify_level = [&](const PriceLevel& lvl, Side expected_side) -> bool {
        if (lvl.empty()) {
            return lvl.total_qty == 0 && lvl.order_count == 0 && lvl.head == nullptr &&
                   lvl.tail == nullptr;
        }
        Qty sum_qty = 0;
        uint32_t count = 0;
        const Order* prev = nullptr;
        const Order* curr = lvl.head;
        while (curr != nullptr) {
            if (!curr->active || curr->qty == 0 || curr->side != expected_side ||
                curr->price_ticks != lvl.price_ticks || curr->level != &lvl ||
                curr->prev != prev) {
                return false;
            }
            if (order_map_.find(curr->order_id) != curr) {
                return false;
            }
            sum_qty += curr->qty;
            ++count;
            prev = curr;
            curr = curr->next;
        }
        if (prev != lvl.tail || sum_qty != lvl.total_qty || count != lvl.order_count) {
            return false;
        }
        counted_orders += count;
        return true;
    };

    auto verify_ladder = [&](const LadderSide& ladder, Side side) -> bool {
        const size_t expected_best =
            (side == Side::Bid) ? ladder.find_highest_bit() : ladder.find_lowest_bit();
        if (ladder.best_idx != expected_best) {
            return false;
        }
        for (size_t i = 0; i < ladder.levels.size(); ++i) {
            const bool bit_set = ((ladder.leaf_bits[i >> 6] >> (i & 63)) & 1ULL) != 0ULL;
            const auto& lvl = ladder.levels[i];
            if (bit_set == lvl.empty()) {
                return false;
            }
            if (!verify_level(lvl, side)) {
                return false;
            }
        }
        return true;
    };

    if (!verify_ladder(bid_ladder_, Side::Bid)) return false;
    if (!verify_ladder(ask_ladder_, Side::Ask)) return false;

    for (const auto& [price, lvl] : bid_overflow_) {
        if (lvl.empty() || lvl.price_ticks != price || !verify_level(lvl, Side::Bid)) {
            return false;
        }
    }
    for (const auto& [price, lvl] : ask_overflow_) {
        if (lvl.empty() || lvl.price_ticks != price || !verify_level(lvl, Side::Ask)) {
            return false;
        }
    }

    if (counted_orders != order_map_.size() || counted_orders != allocator_.in_use()) {
        return false;
    }

    return true;
}

}  // namespace lob
