#include <gtest/gtest.h>

#include <cmath>
#include <random>
#include <unordered_map>
#include <vector>

#include "lob/flat_order_map.hpp"
#include "lob/order_book.hpp"
#include "lob/slab_allocator.hpp"

namespace lob {
namespace {

OrderBookConfig make_test_config() {
    OrderBookConfig cfg{};
    cfg.max_orders = 20'000;
    cfg.order_map_capacity = 65'536;
    cfg.ladder_min_tick = 1000;
    cfg.ladder_size = 4096;
    cfg.ladder_tick_stride = 1;
    return cfg;
}

TEST(SlabAllocatorTest, AllocateReuseAndExhaustion) {
    OrderSlabAllocator alloc(4);
    EXPECT_EQ(alloc.capacity(), 4u);
    EXPECT_EQ(alloc.in_use(), 0u);

    Order* o1 = alloc.allocate();
    Order* o2 = alloc.allocate();
    Order* o3 = alloc.allocate();
    Order* o4 = alloc.allocate();
    ASSERT_NE(o1, nullptr);
    ASSERT_NE(o2, nullptr);
    ASSERT_NE(o3, nullptr);
    ASSERT_NE(o4, nullptr);
    EXPECT_EQ(alloc.allocate(), nullptr);
    EXPECT_EQ(alloc.in_use(), 4u);
    EXPECT_EQ(alloc.peak_in_use(), 4u);

    alloc.deallocate(o2);
    alloc.deallocate(o4);
    EXPECT_EQ(alloc.in_use(), 2u);

    Order* r1 = alloc.allocate();
    Order* r2 = alloc.allocate();
    EXPECT_NE(r1, nullptr);
    EXPECT_NE(r2, nullptr);
    EXPECT_EQ(alloc.allocate(), nullptr);

    alloc.deallocate(o1);
    alloc.deallocate(o3);
    alloc.deallocate(r1);
    alloc.deallocate(r2);
    EXPECT_EQ(alloc.in_use(), 0u);
}

TEST(FlatOrderMapTest, RandomizedDifferentialAgainstStdUnorderedMap) {
    OrderSlabAllocator alloc(4096);
    FlatOrderMap fmap(4096);
    std::unordered_map<OrderId, Order*> ref;

    std::mt19937_64 rng(12345);
    std::vector<OrderId> live_ids;

    for (int step = 0; step < 30'000; ++step) {
        const bool do_insert = live_ids.size() < 200 || (live_ids.size() < 2500 && (rng() % 2 == 0));
        if (do_insert) {
            OrderId id = rng() % 5000;
            if (ref.count(id) == 0) {
                Order* ptr = alloc.allocate();
                ASSERT_NE(ptr, nullptr);
                EXPECT_TRUE(fmap.insert(id, ptr));
                EXPECT_FALSE(fmap.insert(id, ptr));  // Duplicate rejected
                ref[id] = ptr;
                live_ids.push_back(id);
            }
        } else {
            const size_t idx = rng() % live_ids.size();
            const OrderId id = live_ids[idx];
            live_ids[idx] = live_ids.back();
            live_ids.pop_back();

            Order* erased = fmap.erase(id);
            EXPECT_EQ(erased, ref[id]);
            EXPECT_EQ(fmap.find(id), nullptr);
            alloc.deallocate(erased);
            ref.erase(id);
        }

        if (step % 500 == 0) {
            EXPECT_EQ(fmap.size(), ref.size());
            for (const auto& [k, v] : ref) {
                EXPECT_EQ(fmap.find(k), v);
            }
        }
    }
}

TEST(OrderBookTest, EmptyBookHandling) {
    OrderBook book(make_test_config());
    EXPECT_FALSE(book.top_of_book().has_bid());
    EXPECT_FALSE(book.top_of_book().has_ask());
    EXPECT_EQ(book.best_bid(), kInvalidPrice);
    EXPECT_EQ(book.best_ask(), kInvalidPrice);
    EXPECT_FALSE(book.cancel(999));
    EXPECT_FALSE(book.reduce(999, 10));

    auto mod = book.modify(999, 1500, 100, 1);
    EXPECT_FALSE(mod.accepted);

    std::vector<Trade> trades;
    auto mkt = book.add_market(1, Side::Bid, 500, 2, &trades);
    EXPECT_TRUE(mkt.accepted);
    EXPECT_FALSE(mkt.rested);
    EXPECT_EQ(mkt.filled_qty, 0u);
    EXPECT_EQ(mkt.remaining_qty, 500u);
    EXPECT_TRUE(trades.empty());
    EXPECT_EQ(book.active_order_count(), 0u);
    EXPECT_TRUE(book.validate_invariants());
}

TEST(OrderBookTest, PartialFillsAndFifoPriority) {
    OrderBook book(make_test_config());
    std::vector<Trade> trades;

    // Three bids at same price -> strict FIFO: 1, 2, 3
    EXPECT_TRUE(book.add_limit(1, Side::Bid, 1500, 100, 10, &trades).rested);
    EXPECT_TRUE(book.add_limit(2, Side::Bid, 1500, 200, 20, &trades).rested);
    EXPECT_TRUE(book.add_limit(3, Side::Bid, 1500, 150, 30, &trades).rested);
    EXPECT_EQ(book.best_bid(), 1500);
    EXPECT_EQ(book.best_bid_qty(), 450u);

    // Aggressive sell for 140 fills all of order 1 (100) + partial of order 2 (40)
    auto res = book.add_limit(4, Side::Ask, 1500, 140, 40, &trades);
    EXPECT_TRUE(res.accepted);
    EXPECT_FALSE(res.rested);
    EXPECT_EQ(res.filled_qty, 140u);
    EXPECT_EQ(res.remaining_qty, 0u);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].resting_order_id, 1u);
    EXPECT_EQ(trades[0].qty, 100u);
    EXPECT_EQ(trades[0].price_ticks, 1500);
    EXPECT_EQ(trades[1].resting_order_id, 2u);
    EXPECT_EQ(trades[1].qty, 40u);
    EXPECT_EQ(trades[1].price_ticks, 1500);

    EXPECT_EQ(book.find_order(1), nullptr);
    ASSERT_NE(book.find_order(2), nullptr);
    EXPECT_EQ(book.find_order(2)->qty, 160u);
    EXPECT_EQ(book.best_bid_qty(), 310u);
    EXPECT_TRUE(book.validate_invariants());
}

TEST(OrderBookTest, MultiLevelSweepLimitAndMarket) {
    OrderBook book(make_test_config());
    std::vector<Trade> trades;

    book.add_limit(10, Side::Ask, 1501, 100, 1);
    book.add_limit(11, Side::Ask, 1502, 150, 2);
    book.add_limit(12, Side::Ask, 1503, 200, 3);
    book.add_limit(13, Side::Ask, 1505, 300, 4);

    // Crossing limit bid at 1503 for 500 sweeps 1501 (100), 1502 (150), 1503 (200),
    // and rests remaining 50 at 1503 (never crossing 1505!).
    auto res = book.add_limit(20, Side::Bid, 1503, 500, 5, &trades);
    EXPECT_TRUE(res.accepted);
    EXPECT_TRUE(res.rested);
    EXPECT_EQ(res.filled_qty, 450u);
    EXPECT_EQ(res.remaining_qty, 50u);
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].price_ticks, 1501);
    EXPECT_EQ(trades[1].price_ticks, 1502);
    EXPECT_EQ(trades[2].price_ticks, 1503);

    EXPECT_EQ(book.best_bid(), 1503);
    EXPECT_EQ(book.best_bid_qty(), 50u);
    EXPECT_EQ(book.best_ask(), 1505);
    EXPECT_EQ(book.best_ask_qty(), 300u);
    EXPECT_TRUE(book.validate_invariants());

    // Market buy for 400 sweeps remaining ask (300) and discards unfilled 100
    trades.clear();
    auto mkt = book.add_market(21, Side::Bid, 400, 6, &trades);
    EXPECT_TRUE(mkt.accepted);
    EXPECT_FALSE(mkt.rested);
    EXPECT_EQ(mkt.filled_qty, 300u);
    EXPECT_EQ(mkt.remaining_qty, 100u);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].price_ticks, 1505);
    EXPECT_EQ(book.best_ask(), kInvalidPrice);
    EXPECT_TRUE(book.validate_invariants());
}

TEST(OrderBookTest, CrossedBookEdgeCasesNeverLeaveBookCrossed) {
    OrderBook book(make_test_config());
    book.add_limit(1, Side::Bid, 1500, 100, 1);
    book.add_limit(2, Side::Ask, 1502, 100, 2);

    // Ask priced deeply below best bid (1490 < 1500) must execute at resting 1500,
    // and rest remainder at 1490 (now ask side only, no bids left!).
    std::vector<Trade> trades;
    auto res = book.add_limit(3, Side::Ask, 1490, 250, 3, &trades);
    EXPECT_EQ(res.filled_qty, 100u);
    EXPECT_EQ(res.remaining_qty, 150u);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].price_ticks, 1500);  // Resting price improvement!
    EXPECT_EQ(book.best_bid(), kInvalidPrice);
    EXPECT_EQ(book.best_ask(), 1490);
    EXPECT_TRUE(book.validate_invariants());
}

TEST(OrderBookTest, CancelHeadMiddleTailAndEmptyLevel) {
    OrderBook book(make_test_config());
    book.add_limit(1, Side::Bid, 1500, 100, 1);
    book.add_limit(2, Side::Bid, 1500, 200, 2);
    book.add_limit(3, Side::Bid, 1500, 300, 3);
    book.add_limit(4, Side::Bid, 1499, 50, 4);

    EXPECT_TRUE(book.cancel(2));  // middle
    EXPECT_EQ(book.best_bid_qty(), 400u);
    EXPECT_TRUE(book.validate_invariants());

    EXPECT_TRUE(book.cancel(1));  // head
    EXPECT_EQ(book.best_bid_qty(), 300u);
    EXPECT_TRUE(book.validate_invariants());

    EXPECT_TRUE(book.cancel(3));  // tail -> empties 1500 -> best bid drops to 1499
    EXPECT_EQ(book.best_bid(), 1499);
    EXPECT_EQ(book.best_bid_qty(), 50u);
    EXPECT_FALSE(book.cancel(3));  // double cancel rejected
    EXPECT_EQ(book.cancel_price_level(Side::Bid, 1499), 1u);
    EXPECT_EQ(book.best_bid(), kInvalidPrice);
    EXPECT_TRUE(book.validate_invariants());
}

TEST(OrderBookTest, ModifyPriorityPreservationVsPriorityLoss) {
    OrderBook book(make_test_config());
    book.add_limit(1, Side::Bid, 1500, 100, 10);
    book.add_limit(2, Side::Bid, 1500, 100, 20);

    // 1. Quantity decrease at same price -> preserves FIFO priority (order 1 stays ahead of 2).
    auto dec = book.modify(1, 1500, 60, 30);
    EXPECT_TRUE(dec.accepted);
    EXPECT_TRUE(dec.rested);
    EXPECT_EQ(book.best_bid_qty(), 160u);

    std::vector<Trade> trades;
    book.add_market(100, Side::Ask, 60, 31, &trades);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].resting_order_id, 1u);  // Order 1 filled first!
    EXPECT_TRUE(book.validate_invariants());

    // 2. Quantity increase at same price -> loses FIFO priority (moves behind order 3).
    book.add_limit(3, Side::Bid, 1500, 100, 40);
    auto inc = book.modify(2, 1500, 150, 50);
    EXPECT_TRUE(inc.accepted);
    EXPECT_TRUE(inc.rested);

    trades.clear();
    book.add_market(101, Side::Ask, 100, 51, &trades);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].resting_order_id, 3u);  // Order 3 filled ahead of modified order 2!
    EXPECT_TRUE(book.validate_invariants());

    // 3. Price change crossing opposite side -> executes aggressively.
    book.add_limit(10, Side::Ask, 1505, 100, 60);
    trades.clear();
    auto cross = book.modify(2, 1505, 150, 61, &trades);
    EXPECT_TRUE(cross.accepted);
    EXPECT_EQ(cross.filled_qty, 100u);
    EXPECT_EQ(cross.remaining_qty, 50u);
    EXPECT_EQ(book.best_bid(), 1505);
    EXPECT_EQ(book.best_ask(), kInvalidPrice);
    EXPECT_TRUE(book.validate_invariants());
}

TEST(OrderBookTest, OverflowPricesInteractSeamlesslyWithLadder) {
    OrderBook book(make_test_config());  // ladder is [1000, 5096)
    book.add_limit(1, Side::Bid, 500, 100, 1);    // below ladder -> overflow
    book.add_limit(2, Side::Bid, 1500, 100, 2);   // in ladder
    book.add_limit(3, Side::Bid, 9000, 100, 3);   // above ladder -> overflow

    EXPECT_EQ(book.best_bid(), 9000);

    std::vector<LevelSnapshot> lvls;
    book.top_levels(Side::Bid, 5, lvls);
    ASSERT_EQ(lvls.size(), 3u);
    EXPECT_EQ(lvls[0].price_ticks, 9000);
    EXPECT_EQ(lvls[1].price_ticks, 1500);
    EXPECT_EQ(lvls[2].price_ticks, 500);

    // Market sell sweeps overflow (9000), ladder (1500), overflow (500) in strict price order!
    std::vector<Trade> trades;
    auto mkt = book.add_market(99, Side::Ask, 250, 4, &trades);
    EXPECT_EQ(mkt.filled_qty, 250u);
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].price_ticks, 9000);
    EXPECT_EQ(trades[1].price_ticks, 1500);
    EXPECT_EQ(trades[2].price_ticks, 500);
    EXPECT_EQ(book.best_bid(), 500);
    EXPECT_EQ(book.best_bid_qty(), 50u);
    EXPECT_TRUE(book.validate_invariants());
}

TEST(OrderBookTest, MicroPriceAndOrderBookImbalance) {
    OrderBook book(make_test_config());
    book.add_limit(1, Side::Bid, 1500, 300, 1);
    book.add_limit(2, Side::Ask, 1502, 100, 2);

    // Micro-price = (1502 * 300 + 1500 * 100) / 400 = 1501.5
    EXPECT_NEAR(book.micro_price_ticks(), 1501.5, 1e-9);
    // OBI(depth=1) = (300 - 100) / 400 = +0.5
    EXPECT_NEAR(book.order_book_imbalance(1, 0.5), 0.5, 1e-9);
}

TEST(OrderBookTest, RandomizedStressInvariantsAndZeroLeaks) {
    OrderBook book(make_test_config());
    std::mt19937_64 rng(2026);
    std::vector<OrderId> live_ids;
    OrderId next_id = 1;

    for (int i = 0; i < 50'000; ++i) {
        const int op = static_cast<int>(rng() % 100);
        const Timestamp ts = static_cast<Timestamp>(i + 1);
        if (live_ids.size() < 50 || op < 55) {
            const Side side = (rng() % 2 == 0) ? Side::Bid : Side::Ask;
            const PriceTicks px = 1500 + static_cast<PriceTicks>(rng() % 40) - 20;
            const Qty qty = 10 + (rng() % 200);
            const OrderId id = next_id++;
            auto res = book.add_limit(id, side, px, qty, ts);
            if (res.rested) {
                live_ids.push_back(id);
            }
        } else if (op < 75) {
            const size_t idx = rng() % live_ids.size();
            book.cancel(live_ids[idx]);
            live_ids[idx] = live_ids.back();
            live_ids.pop_back();
        } else if (op < 90) {
            const size_t idx = rng() % live_ids.size();
            const PriceTicks px = 1500 + static_cast<PriceTicks>(rng() % 40) - 20;
            const Qty qty = 10 + (rng() % 200);
            book.modify(live_ids[idx], px, qty, ts);
        } else {
            const Side side = (rng() % 2 == 0) ? Side::Bid : Side::Ask;
            book.add_market(next_id++, side, 50 + (rng() % 300), ts);
        }

        if (i % 2500 == 0) {
            ASSERT_TRUE(book.validate_invariants()) << "Invariant failed at step " << i;
        }
    }

    EXPECT_TRUE(book.validate_invariants());
    book.clear();
    EXPECT_EQ(book.active_order_count(), 0u);
    EXPECT_EQ(book.slab_in_use(), 0u);
    EXPECT_TRUE(book.validate_invariants());
}

}  // namespace
}  // namespace lob
