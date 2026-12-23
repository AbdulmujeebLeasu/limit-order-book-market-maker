#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "lob/lobster_parser.hpp"
#include "lob/order_book.hpp"
#include "lob/types.hpp"

namespace lob {

enum class StrategyMode : uint8_t {
    SymmetricFixedSpread = 0,
    AvellanedaStoikov = 1,
    AvellanedaStoikovOBI = 2,
};

struct MarketMakerConfig {
    StrategyMode mode{StrategyMode::AvellanedaStoikovOBI};

    // Exchange tick / price scaling: LOBSTER stores prices as dollars * 10000.
    double price_scale{10000.0};
    PriceTicks tick_size_ticks{100};  // $0.01 = 100 LOBSTER ticks

    // Order & risk limits (inventory measured in lots of `lot_size` shares)
    Qty lot_size{100};
    int64_t max_inventory_lots{10};

    // Avellaneda-Stoikov calibrated parameters (in dollars and seconds)
    double sigma{0.04};          // Volatility ($ / sqrt(sec))
    double gamma{0.01};          // Risk aversion (1 / $)
    double kappa{15.0};          // Order arrival intensity decay (1 / $)
    double session_start_sec{34200.0};  // 09:30:00
    double session_end_sec{57600.0};    // 16:00:00
    // If > 0, caps (T - t) to a rolling risk horizon (seconds); if <= 0, uses exact (T - t).
    double max_horizon_sec{0.0};

    // Micro-price & multi-level Order Book Imbalance skew parameters
    double micro_price_weight{0.5};  // Weight on micro-price vs mid-price in [0, 1]
    double obi_skew_weight{0.35};    // Skew multiplier (in units of spread) applied to OBI
    size_t obi_depth{5};
    double obi_decay{0.5};

    // Symmetric fixed-spread baseline parameter (in dollars)
    double fixed_spread_dollars{0.10};

    // Execution & latency realism
    Timestamp quote_refresh_ns{100'000'000ULL};  // 100 ms quote refresh cadence
    Timestamp min_quote_age_ns{5'000'000ULL};    // 5 ms minimum order-entry latency
    bool use_queue_priority{true};

    // Realistic maker-taker fee tiers ($ per share; negative = maker rebate)
    double maker_fee_per_share{-0.0020};  // NASDAQ Tier 1: -$0.0020/share rebate
    double taker_fee_per_share{0.0030};   // NASDAQ Tier 1: +$0.0030/share fee

    // Time-series logging cadence (seconds)
    double sample_interval_sec{1.0};
};

struct QuoteDecision {
    bool quote_bid{false};
    bool quote_ask{false};
    PriceTicks bid_ticks{kInvalidPrice};
    PriceTicks ask_ticks{kInvalidPrice};
    double reservation_price{0.0};
    double optimal_spread{0.0};
    double effective_mid{0.0};
    double obi{0.0};
};

struct TimeSeriesPoint {
    double time_sec{0.0};
    double mid_price{0.0};
    double micro_price{0.0};
    double reservation_price{0.0};
    double quoted_bid{0.0};
    double quoted_ask{0.0};
    double quoted_spread{0.0};
    double market_spread{0.0};
    double obi{0.0};
    int64_t inventory_lots{0};
    int64_t inventory_shares{0};
    double cash{0.0};
    double gross_pnl{0.0};
    double net_pnl{0.0};
    double cumulative_fees{0.0};
};

struct BacktestSummary {
    std::string strategy_name;
    double gross_pnl{0.0};
    double net_pnl{0.0};
    double total_fees{0.0};  // Negative means net rebate earned
    double annualized_sharpe_net{0.0};
    double annualized_sharpe_gross{0.0};
    double max_drawdown_net{0.0};
    double inventory_std_lots{0.0};
    int64_t terminal_inventory_lots{0};
    int64_t max_abs_inventory_lots{0};
    double mean_quoted_spread{0.0};
    uint64_t bid_fills{0};
    uint64_t ask_fills{0};
    uint64_t total_shares_traded{0};
    double turnover_dollars{0.0};
};

struct BacktestResult {
    BacktestSummary summary;
    std::vector<TimeSeriesPoint> series;
};

struct CalibrationResult {
    double sigma_per_sqrt_sec{0.0};
    double arrival_A_mle{0.0};
    double arrival_kappa_mle{0.0};
    double arrival_A_ols{0.0};
    double arrival_kappa_ols{0.0};
    double mean_spread_dollars{0.0};
    size_t mid_samples{0};
    size_t execution_samples{0};
};

class AvellanedaStoikovMaker {
public:
    explicit AvellanedaStoikovMaker(const MarketMakerConfig& config);

    // Pure analytical Avellaneda-Stoikov reservation price:
    //   r(s, q, t) = s - q * gamma * sigma^2 * (T - t)
    [[nodiscard]] static double reservation_price(double s,
                                                  double q_lots,
                                                  double gamma,
                                                  double sigma,
                                                  double time_remaining_sec) noexcept;

    // Pure analytical Avellaneda-Stoikov optimal total spread:
    //   delta_a + delta_b = gamma * sigma^2 * (T - t) + (2 / gamma) * ln(1 + gamma / kappa)
    [[nodiscard]] static double optimal_spread(double gamma,
                                               double sigma,
                                               double kappa,
                                               double time_remaining_sec) noexcept;

    // Computes optimal bid/ask quotes given the live OrderBook state, current inventory,
    // and current timestamp (seconds since midnight).
    [[nodiscard]] QuoteDecision compute_quotes(const OrderBook& book,
                                               int64_t inventory_lots,
                                               double time_sec) const noexcept;

    [[nodiscard]] const MarketMakerConfig& config() const noexcept { return config_; }

private:
    [[nodiscard]] PriceTicks floor_to_tick(double price_dollars) const noexcept;
    [[nodiscard]] PriceTicks ceil_to_tick(double price_dollars) const noexcept;

    MarketMakerConfig config_;
};

// Calibrates intraday volatility sigma and arrival intensity lambda(delta) = A * exp(-kappa * delta)
// directly from LOBSTER messages and reference snapshots.
CalibrationResult calibrate_from_lobster(const std::vector<LobsterMessage>& messages,
                                         const std::vector<LobsterBookRow>& snapshots,
                                         double price_scale = 10000.0,
                                         double vol_sample_sec = 1.0);

// Runs an event-driven backtest of a market-making strategy over a slice [start_idx, end_idx)
// of a LOBSTER Level 3 feed using our C++20 OrderBook matching engine.
BacktestResult run_lobster_backtest(const std::vector<LobsterMessage>& messages,
                                    const std::vector<LobsterBookRow>& snapshots,
                                    const MarketMakerConfig& mm_config,
                                    const OrderBookConfig& book_config,
                                    size_t start_idx = 0,
                                    size_t end_idx = 0);

}  // namespace lob
