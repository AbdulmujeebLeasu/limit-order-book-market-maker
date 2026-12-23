#include <gtest/gtest.h>

#include <cmath>

#include "lob/market_maker.hpp"
#include "lob/order_book.hpp"

namespace lob {
namespace {

TEST(MarketMakerTest, AvellanedaStoikovExactFormulas) {
    const double s = 100.0;
    const double gamma = 0.1;
    const double sigma = 0.2;
    const double kappa = 1.5;
    const double tau = 10.0;

    // Zero inventory: reservation price == mid price
    EXPECT_NEAR(AvellanedaStoikovMaker::reservation_price(s, 0.0, gamma, sigma, tau), s, 1e-12);

    // Long inventory q > 0 shifts reservation price DOWN: 100 - 3 * 0.1 * 0.04 * 10 = 99.88
    EXPECT_NEAR(AvellanedaStoikovMaker::reservation_price(s, 3.0, gamma, sigma, tau), 99.88, 1e-12);

    // Short inventory q < 0 shifts reservation price UP: 100 - (-2) * 0.1 * 0.04 * 10 = 100.08
    EXPECT_NEAR(AvellanedaStoikovMaker::reservation_price(s, -2.0, gamma, sigma, tau), 100.08, 1e-12);

    // At terminal time tau = 0, reservation price == s
    EXPECT_NEAR(AvellanedaStoikovMaker::reservation_price(s, 5.0, gamma, sigma, 0.0), s, 1e-12);

    // Optimal total spread: gamma * sigma^2 * tau + (2/gamma) * ln(1 + gamma/kappa)
    const double expected_spread =
        gamma * sigma * sigma * tau + (2.0 / gamma) * std::log(1.0 + gamma / kappa);
    EXPECT_NEAR(AvellanedaStoikovMaker::optimal_spread(gamma, sigma, kappa, tau),
                expected_spread, 1e-12);

    // Spread strictly increases with volatility and decreases with arrival decay kappa
    EXPECT_GT(AvellanedaStoikovMaker::optimal_spread(gamma, sigma * 2.0, kappa, tau),
              expected_spread);
    EXPECT_LT(AvellanedaStoikovMaker::optimal_spread(gamma, sigma, kappa * 2.0, tau),
              expected_spread);
}

TEST(MarketMakerTest, OBISkewAndInventoryLimits) {
    OrderBookConfig bcfg{};
    bcfg.max_orders = 1000;
    bcfg.order_map_capacity = 4096;
    bcfg.ladder_min_tick = 990'000;
    bcfg.ladder_size = 4000;
    bcfg.ladder_tick_stride = 100;

    OrderBook book(bcfg);
    // Heavy bid imbalance: bid 100.00 x 1000 vs ask 100.10 x 100
    book.add_limit(1, Side::Bid, 1'000'000, 1000, 1);
    book.add_limit(2, Side::Ask, 1'001'000, 100, 2);

    MarketMakerConfig mcfg{};
    mcfg.mode = StrategyMode::AvellanedaStoikovOBI;
    mcfg.price_scale = 10000.0;
    mcfg.tick_size_ticks = 100;
    mcfg.sigma = 0.02;
    mcfg.gamma = 0.05;
    mcfg.kappa = 10.0;
    mcfg.session_end_sec = 40000.0;
    mcfg.max_inventory_lots = 5;
    mcfg.micro_price_weight = 0.5;
    mcfg.obi_skew_weight = 0.4;

    AvellanedaStoikovMaker maker(mcfg);

    // Positive OBI shifts effective fair price & reservation price ABOVE mid (100.05)
    const auto q0 = maker.compute_quotes(book, 0, 39900.0);
    EXPECT_TRUE(q0.quote_bid);
    EXPECT_TRUE(q0.quote_ask);
    EXPECT_GT(q0.obi, 0.5);
    EXPECT_GT(q0.effective_mid, 100.05);
    EXPECT_LT(q0.bid_ticks, q0.ask_ticks);

    // Long inventory at hard limit disables bid quoting while keeping ask quoting active
    const auto q_max = maker.compute_quotes(book, 5, 39900.0);
    EXPECT_FALSE(q_max.quote_bid);
    EXPECT_TRUE(q_max.quote_ask);

    // Short inventory at -hard limit disables ask quoting while keeping bid quoting active
    const auto q_min = maker.compute_quotes(book, -5, 39900.0);
    EXPECT_TRUE(q_min.quote_bid);
    EXPECT_FALSE(q_min.quote_ask);
}

}  // namespace
}  // namespace lob
