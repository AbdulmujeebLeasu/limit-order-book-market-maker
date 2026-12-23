#include <gtest/gtest.h>

#include <vector>

#include "lob/lobster_parser.hpp"
#include "lob/order_book.hpp"

namespace lob {
namespace {

TEST(LobsterParserTest, ParseMessageLineExactNanoseconds) {
    LobsterMessage msg{};
    ASSERT_TRUE(LobsterParser::parse_message_line(
        "34200.004241176,1,16113575,18,5859400,1", msg));
    EXPECT_EQ(msg.timestamp_ns, 34200'004'241'176ULL);
    EXPECT_NEAR(msg.time_sec, 34200.004241176, 1e-9);
    EXPECT_EQ(msg.type, LobsterEventType::Submission);
    EXPECT_EQ(msg.order_id, 16113575u);
    EXPECT_EQ(msg.size, 18u);
    EXPECT_EQ(msg.price_ticks, 5859400);
    EXPECT_EQ(msg.side, Side::Bid);

    ASSERT_TRUE(LobsterParser::parse_message_line(
        "34200.125,4,16113575,10,5859400,-1\r", msg));
    EXPECT_EQ(msg.timestamp_ns, 34200'125'000'000ULL);
    EXPECT_EQ(msg.type, LobsterEventType::VisibleExecution);
    EXPECT_EQ(msg.side, Side::Ask);
}

TEST(LobsterParserTest, ParseOrderbookLineWithDummySentinels) {
    LobsterBookRow row{};
    ASSERT_TRUE(LobsterParser::parse_orderbook_line(
        "5859400,200,5853300,18,9999999999,0,-9999999999,0", 2, row));
    ASSERT_EQ(row.asks.size(), 1u);
    ASSERT_EQ(row.bids.size(), 1u);
    EXPECT_EQ(row.asks[0].price_ticks, 5859400);
    EXPECT_EQ(row.asks[0].total_qty, 200u);
    EXPECT_EQ(row.bids[0].price_ticks, 5853300);
    EXPECT_EQ(row.bids[0].total_qty, 18u);
}

TEST(LobsterReplayerTest, ExactTopOfBookVerificationAcrossAllEventTypes) {
    OrderBookConfig cfg{};
    cfg.max_orders = 10'000;
    cfg.order_map_capacity = 32'768;
    cfg.ladder_min_tick = 5'800'000;
    cfg.ladder_size = 10'000;
    cfg.ladder_tick_stride = 100;

    OrderBook book(cfg);
    LobsterReplayer replayer(book);

    std::vector<LobsterMessage> msgs;
    std::vector<LobsterBookRow> snaps;

    auto add_event = [&](const char* mline, const char* bline) {
        LobsterMessage m{};
        LobsterBookRow b{};
        ASSERT_TRUE(LobsterParser::parse_message_line(mline, m));
        ASSERT_TRUE(LobsterParser::parse_orderbook_line(bline, 2, b));
        msgs.push_back(m);
        snaps.push_back(std::move(b));
    };

    // Row 0: Initial state after msg 0 (submission of order 1001, bid 5850000 x 100)
    add_event("34200.001,1,1001,100,5850000,1",
              "5850500,200,5850000,100,5851000,300,5849500,150");
    // Row 1: New better bid 1002 at 5850200 x 50
    add_event("34200.002,1,1002,50,5850200,1",
              "5850500,200,5850200,50,5851000,300,5850000,100");
    // Row 2: Partial cancel of 1002 by 20 -> 30 remaining
    add_event("34200.003,2,1002,20,5850200,1",
              "5850500,200,5850200,30,5851000,300,5850000,100");
    // Row 3: Hidden execution (type 5) -> book unchanged
    add_event("34200.004,5,0,40,5850300,-1",
              "5850500,200,5850200,30,5851000,300,5850000,100");
    // Row 4: Visible execution of pre-market ask at 5850500 for 200 -> clears level, best ask becomes 5851000
    add_event("34200.005,4,999999,200,5850500,-1",
              "5851000,300,5850200,30,9999999999,0,5850000,100");
    // Row 5: Full deletion of 1002 -> best bid returns to 5850000 x 100
    add_event("34200.006,3,1002,30,5850200,1",
              "5851000,300,5850000,100,9999999999,0,5849500,150");

    const auto stats = replayer.replay_and_verify(msgs, snaps, 2);
    EXPECT_EQ(stats.checked_snapshots, 5u);
    EXPECT_EQ(stats.tob_price_matches, 5u);
    EXPECT_EQ(stats.tob_exact_matches, 5u);
    EXPECT_EQ(stats.tob_mismatches, 0u);
    EXPECT_EQ(stats.hidden_executions, 1u);
    EXPECT_EQ(stats.visible_executions, 1u);
    EXPECT_TRUE(book.validate_invariants());
}

}  // namespace
}  // namespace lob
