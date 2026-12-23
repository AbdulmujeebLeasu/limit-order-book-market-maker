#include "lob/market_maker.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace lob {

namespace {

std::string mode_to_string(StrategyMode mode) {
    switch (mode) {
        case StrategyMode::SymmetricFixedSpread:
            return "Symmetric_Fixed_Spread";
        case StrategyMode::AvellanedaStoikov:
            return "Avellaneda_Stoikov";
        case StrategyMode::AvellanedaStoikovOBI:
            return "Avellaneda_Stoikov_OBI";
    }
    return "Unknown";
}

struct RestingMakerQuote {
    bool active{false};
    PriceTicks price_ticks{kInvalidPrice};
    Qty remaining_qty{0};
    Qty queue_ahead{0};
    Timestamp placed_ns{0};
};

}  // namespace

AvellanedaStoikovMaker::AvellanedaStoikovMaker(const MarketMakerConfig& config)
    : config_(config) {}

double AvellanedaStoikovMaker::reservation_price(double s,
                                                 double q_lots,
                                                 double gamma,
                                                 double sigma,
                                                 double time_remaining_sec) noexcept {
    const double tau = std::max(0.0, time_remaining_sec);
    return s - q_lots * gamma * sigma * sigma * tau;
}

double AvellanedaStoikovMaker::optimal_spread(double gamma,
                                              double sigma,
                                              double kappa,
                                              double time_remaining_sec) noexcept {
    const double tau = std::max(0.0, time_remaining_sec);
    const double g = std::max(gamma, 1e-12);
    const double k = std::max(kappa, 1e-12);
    return g * sigma * sigma * tau + (2.0 / g) * std::log(1.0 + g / k);
}

PriceTicks AvellanedaStoikovMaker::floor_to_tick(double price_dollars) const noexcept {
    const double raw_ticks = price_dollars * config_.price_scale;
    const double step = static_cast<double>(config_.tick_size_ticks);
    return static_cast<PriceTicks>(std::floor(raw_ticks / step + 1e-9)) * config_.tick_size_ticks;
}

PriceTicks AvellanedaStoikovMaker::ceil_to_tick(double price_dollars) const noexcept {
    const double raw_ticks = price_dollars * config_.price_scale;
    const double step = static_cast<double>(config_.tick_size_ticks);
    return static_cast<PriceTicks>(std::ceil(raw_ticks / step - 1e-9)) * config_.tick_size_ticks;
}

QuoteDecision AvellanedaStoikovMaker::compute_quotes(const OrderBook& book,
                                                     int64_t inventory_lots,
                                                     double time_sec) const noexcept {
    QuoteDecision qd{};
    const TopOfBook tob = book.top_of_book();
    if (!tob.has_both()) {
        return qd;
    }

    const double best_bid_d = static_cast<double>(tob.best_bid) / config_.price_scale;
    const double best_ask_d = static_cast<double>(tob.best_ask) / config_.price_scale;
    const double mid_d = 0.5 * (best_bid_d + best_ask_d);
    const double market_spread_d = best_ask_d - best_bid_d;

    const double micro_d = book.micro_price_ticks() / config_.price_scale;
    const double obi = book.order_book_imbalance(config_.obi_depth, config_.obi_decay);
    qd.obi = obi;

    double tau = std::max(0.0, config_.session_end_sec - time_sec);
    if (config_.max_horizon_sec > 0.0) {
        tau = std::min(tau, config_.max_horizon_sec);
    }

    double ref_price = mid_d;
    double res_price = mid_d;
    double spread = config_.fixed_spread_dollars;

    if (config_.mode == StrategyMode::SymmetricFixedSpread) {
        ref_price = mid_d;
        res_price = mid_d;
        spread = config_.fixed_spread_dollars;
    } else if (config_.mode == StrategyMode::AvellanedaStoikov) {
        ref_price = mid_d;
        res_price = reservation_price(ref_price, static_cast<double>(inventory_lots),
                                      config_.gamma, config_.sigma, tau);
        spread = optimal_spread(config_.gamma, config_.sigma, config_.kappa, tau);
    } else {
        // Avellaneda-Stoikov + Micro-Price & Multi-Level OBI adverse-selection skew
        ref_price = mid_d + config_.micro_price_weight * (micro_d - mid_d) +
                    config_.obi_skew_weight * obi * market_spread_d;
        res_price = reservation_price(ref_price, static_cast<double>(inventory_lots),
                                      config_.gamma, config_.sigma, tau);
        spread = optimal_spread(config_.gamma, config_.sigma, config_.kappa, tau);
    }

    qd.effective_mid = ref_price;
    qd.reservation_price = res_price;
    qd.optimal_spread = spread;

    const double half_spread = 0.5 * spread;
    PriceTicks bid_t = floor_to_tick(res_price - half_spread);
    PriceTicks ask_t = ceil_to_tick(res_price + half_spread);

    // Realistic passive maker discipline: join or rest behind the live market touch
    // (prevents unmodeled inside-spread penny-jumping in historical Level 3 replay).
    if (bid_t > tob.best_bid) {
        bid_t = tob.best_bid;
    }
    if (ask_t < tob.best_ask) {
        ask_t = tob.best_ask;
    }
    if (ask_t <= bid_t) {
        ask_t = bid_t + config_.tick_size_ticks;
    }

    qd.bid_ticks = bid_t;
    qd.ask_ticks = ask_t;
    qd.quote_bid = (inventory_lots < config_.max_inventory_lots) && (bid_t > 0);
    qd.quote_ask = (inventory_lots > -config_.max_inventory_lots) && (ask_t > 0);
    return qd;
}

CalibrationResult calibrate_from_lobster(const std::vector<LobsterMessage>& messages,
                                         const std::vector<LobsterBookRow>& snapshots,
                                         double price_scale,
                                         double vol_sample_sec) {
    CalibrationResult cal{};
    const size_t n = std::min(messages.size(), snapshots.size());
    if (n < 2) {
        return cal;
    }

    // 1. Estimate intraday arithmetic volatility sigma ($ / sqrt(sec)) on a fixed time grid
    std::vector<double> sampled_mids;
    double last_sample_t = -1.0;
    double spread_sum = 0.0;
    size_t spread_count = 0;

    std::vector<double> fill_distances;
    fill_distances.reserve(n / 10);

    const double t_start = messages.front().time_sec;
    const double t_end = messages.back().time_sec;
    const double duration = std::max(1.0, t_end - t_start);

    for (size_t i = 0; i < n; ++i) {
        const auto& snap = snapshots[i];
        if (snap.bids.empty() || snap.asks.empty()) {
            continue;
        }
        const double bid = static_cast<double>(snap.bids[0].price_ticks) / price_scale;
        const double ask = static_cast<double>(snap.asks[0].price_ticks) / price_scale;
        const double mid = 0.5 * (bid + ask);
        spread_sum += (ask - bid);
        ++spread_count;

        const double t = messages[i].time_sec;
        if (last_sample_t < 0.0 || (t - last_sample_t) >= vol_sample_sec) {
            sampled_mids.push_back(mid);
            last_sample_t = t;
        }

        // Collect observed fill distances from pre-trade mid-price for visible executions
        if (i > 0 && messages[i].type == LobsterEventType::VisibleExecution) {
            const auto& prev_snap = snapshots[i - 1];
            if (!prev_snap.bids.empty() && !prev_snap.asks.empty()) {
                const double prev_mid =
                    0.5 * (static_cast<double>(prev_snap.bids[0].price_ticks) +
                           static_cast<double>(prev_snap.asks[0].price_ticks)) /
                    price_scale;
                const double exec_p =
                    static_cast<double>(messages[i].price_ticks) / price_scale;
                const double dist = std::abs(exec_p - prev_mid);
                if (dist > 0.0 && dist < 5.0) {
                    fill_distances.push_back(dist);
                }
            }
        }
    }

    cal.mid_samples = sampled_mids.size();
    cal.mean_spread_dollars =
        spread_count > 0 ? (spread_sum / static_cast<double>(spread_count)) : 0.0;

    if (sampled_mids.size() >= 2) {
        double sum_sq = 0.0;
        for (size_t i = 1; i < sampled_mids.size(); ++i) {
            const double d = sampled_mids[i] - sampled_mids[i - 1];
            sum_sq += d * d;
        }
        const double var_per_sec =
            sum_sq / (static_cast<double>(sampled_mids.size() - 1) * vol_sample_sec);
        cal.sigma_per_sqrt_sec = std::sqrt(std::max(var_per_sec, 1e-12));
    }

    // 2. Estimate order-arrival intensity lambda(delta) = A * exp(-kappa * delta)
    //    where delta = |p_exec - mid| >= 0 is fill distance from mid-price.
    //    - Unshifted exponential MLE: kappa_mle = 1 / mean(delta), A_mle = N / T.
    //    - Log-linear OLS on empirical survival rates lambda_hat(delta_k) = N(dist >= delta_k) / T.
    cal.execution_samples = fill_distances.size();
    if (fill_distances.size() >= 10) {
        std::sort(fill_distances.begin(), fill_distances.end());
        const double mean_d =
            std::accumulate(fill_distances.begin(), fill_distances.end(), 0.0) /
            static_cast<double>(fill_distances.size());
        const double kappa_mle = 1.0 / std::max(mean_d, 1e-4);
        const double A_mle = static_cast<double>(fill_distances.size()) / duration;
        cal.arrival_kappa_mle = kappa_mle;
        cal.arrival_A_mle = A_mle;

        // Log-linear regression across distance grid starting from 0 to 95th percentile
        const size_t num_bins = 15;
        const double d_max = fill_distances[static_cast<size_t>(0.95 * fill_distances.size())];
        std::vector<double> xs;
        std::vector<double> ys;
        for (size_t b = 0; b < num_bins; ++b) {
            const double delta =
                d_max * (static_cast<double>(b) / static_cast<double>(num_bins - 1));
            auto it = std::lower_bound(fill_distances.begin(), fill_distances.end(), delta);
            const size_t count = static_cast<size_t>(fill_distances.end() - it);
            if (count >= 5) {
                const double rate = static_cast<double>(count) / duration;
                xs.push_back(delta);
                ys.push_back(std::log(rate));
            }
        }

        if (xs.size() >= 2) {
            const double mx =
                std::accumulate(xs.begin(), xs.end(), 0.0) / static_cast<double>(xs.size());
            const double my =
                std::accumulate(ys.begin(), ys.end(), 0.0) / static_cast<double>(ys.size());
            double num = 0.0;
            double den = 0.0;
            for (size_t i = 0; i < xs.size(); ++i) {
                num += (xs[i] - mx) * (ys[i] - my);
                den += (xs[i] - mx) * (xs[i] - mx);
            }
            if (den > 1e-12) {
                const double slope = num / den;
                const double intercept = my - slope * mx;
                cal.arrival_kappa_ols = std::max(-slope, 0.1);
                cal.arrival_A_ols = std::exp(intercept);
            } else {
                cal.arrival_kappa_ols = kappa_mle;
                cal.arrival_A_ols = A_mle;
            }
        } else {
            cal.arrival_kappa_ols = kappa_mle;
            cal.arrival_A_ols = A_mle;
        }
    }

    return cal;
}

BacktestResult run_lobster_backtest(const std::vector<LobsterMessage>& messages,
                                    const std::vector<LobsterBookRow>& snapshots,
                                    const MarketMakerConfig& mm_config,
                                    const OrderBookConfig& book_config,
                                    size_t start_idx,
                                    size_t end_idx) {
    BacktestResult res{};
    res.summary.strategy_name = mode_to_string(mm_config.mode);

    const size_t total_n = std::min(messages.size(), snapshots.size());
    if (total_n < 2) {
        return res;
    }
    if (end_idx == 0 || end_idx > total_n) {
        end_idx = total_n;
    }
    if (start_idx + 1 >= end_idx) {
        return res;
    }

    OrderBook book(book_config);
    LobsterReplayer replayer(book);
    replayer.seed_initial_snapshot(snapshots[start_idx], &messages[start_idx]);

    MarketMakerConfig local_cfg = mm_config;
    local_cfg.session_start_sec = messages[start_idx].time_sec;
    local_cfg.session_end_sec = messages[end_idx - 1].time_sec;
    AvellanedaStoikovMaker maker(local_cfg);

    RestingMakerQuote my_bid{};
    RestingMakerQuote my_ask{};

    int64_t inventory_shares = 0;
    double cash = 0.0;
    double cumulative_fees = 0.0;
    uint64_t bid_fills = 0;
    uint64_t ask_fills = 0;
    uint64_t total_shares = 0;
    double turnover = 0.0;
    int64_t max_abs_inv_lots = 0;

    Timestamp last_quote_ns = 0;
    double last_sample_sec = -1.0;

    double spread_sum = 0.0;
    size_t spread_obs = 0;

    auto execute_maker_fill = [&](Side fill_side, PriceTicks price_ticks, Qty fill_qty) {
        const double px = static_cast<double>(price_ticks) / local_cfg.price_scale;
        const double notional = px * static_cast<double>(fill_qty);
        const double fee = local_cfg.maker_fee_per_share * static_cast<double>(fill_qty);
        cumulative_fees += fee;
        total_shares += fill_qty;
        turnover += notional;

        if (fill_side == Side::Bid) {
            inventory_shares += static_cast<int64_t>(fill_qty);
            cash -= notional;
            ++bid_fills;
        } else {
            inventory_shares -= static_cast<int64_t>(fill_qty);
            cash += notional;
            ++ask_fills;
        }
        const int64_t inv_lots = inventory_shares / static_cast<int64_t>(local_cfg.lot_size);
        max_abs_inv_lots = std::max(max_abs_inv_lots, std::abs(inv_lots));
    };

    auto refresh_quotes = [&](Timestamp now_ns, double now_sec) {
        const int64_t inv_lots = inventory_shares / static_cast<int64_t>(local_cfg.lot_size);
        const QuoteDecision qd = maker.compute_quotes(book, inv_lots, now_sec);

        if (qd.quote_bid) {
            if (!my_bid.active || my_bid.price_ticks != qd.bid_ticks) {
                my_bid.active = true;
                my_bid.price_ticks = qd.bid_ticks;
                my_bid.remaining_qty = local_cfg.lot_size;
                my_bid.queue_ahead =
                    local_cfg.use_queue_priority ? book.volume_at_price(Side::Bid, qd.bid_ticks) : 0;
                my_bid.placed_ns = now_ns;
            }
        } else {
            my_bid.active = false;
        }

        if (qd.quote_ask) {
            if (!my_ask.active || my_ask.price_ticks != qd.ask_ticks) {
                my_ask.active = true;
                my_ask.price_ticks = qd.ask_ticks;
                my_ask.remaining_qty = local_cfg.lot_size;
                my_ask.queue_ahead =
                    local_cfg.use_queue_priority ? book.volume_at_price(Side::Ask, qd.ask_ticks) : 0;
                my_ask.placed_ns = now_ns;
            }
        } else {
            my_ask.active = false;
        }

        if (qd.quote_bid && qd.quote_ask) {
            spread_sum +=
                static_cast<double>(qd.ask_ticks - qd.bid_ticks) / local_cfg.price_scale;
            ++spread_obs;
        }
        last_quote_ns = now_ns;
        return qd;
    };

    QuoteDecision last_qd =
        refresh_quotes(messages[start_idx].timestamp_ns, messages[start_idx].time_sec);

    for (size_t i = start_idx + 1; i < end_idx; ++i) {
        const auto& msg = messages[i];

        // 1. Check queue drain & passive fills against incoming market order flow BEFORE updating book
        const bool bid_live = my_bid.active &&
                              (msg.timestamp_ns >= my_bid.placed_ns + local_cfg.min_quote_age_ns);
        const bool ask_live = my_ask.active &&
                              (msg.timestamp_ns >= my_ask.placed_ns + local_cfg.min_quote_age_ns);

        if (msg.type == LobsterEventType::VisibleExecution ||
            msg.type == LobsterEventType::HiddenExecution) {
            // LOBSTER convention: Direction = 1 (Bid) means resting BUY limit order executed
            // (i.e., an aggressive SELL hit the bid).
            if (msg.side == Side::Bid && bid_live) {
                if (my_bid.price_ticks > msg.price_ticks) {
                    // Our bid strictly improves the executed price -> immediate fill
                    const Qty fill = std::min(my_bid.remaining_qty, msg.size);
                    execute_maker_fill(Side::Bid, my_bid.price_ticks, fill);
                    my_bid.remaining_qty -= fill;
                    if (my_bid.remaining_qty == 0) my_bid.active = false;
                } else if (my_bid.price_ticks == msg.price_ticks) {
                    // Drain queue ahead of us first
                    if (msg.size > my_bid.queue_ahead) {
                        const Qty avail = msg.size - my_bid.queue_ahead;
                        my_bid.queue_ahead = 0;
                        const Qty fill = std::min(my_bid.remaining_qty, avail);
                        execute_maker_fill(Side::Bid, my_bid.price_ticks, fill);
                        my_bid.remaining_qty -= fill;
                        if (my_bid.remaining_qty == 0) my_bid.active = false;
                    } else {
                        my_bid.queue_ahead -= msg.size;
                    }
                }
            } else if (msg.side == Side::Ask && ask_live) {
                // Resting SELL limit order executed (aggressive BUY lifted the ask).
                if (my_ask.price_ticks < msg.price_ticks) {
                    const Qty fill = std::min(my_ask.remaining_qty, msg.size);
                    execute_maker_fill(Side::Ask, my_ask.price_ticks, fill);
                    my_ask.remaining_qty -= fill;
                    if (my_ask.remaining_qty == 0) my_ask.active = false;
                } else if (my_ask.price_ticks == msg.price_ticks) {
                    if (msg.size > my_ask.queue_ahead) {
                        const Qty avail = msg.size - my_ask.queue_ahead;
                        my_ask.queue_ahead = 0;
                        const Qty fill = std::min(my_ask.remaining_qty, avail);
                        execute_maker_fill(Side::Ask, my_ask.price_ticks, fill);
                        my_ask.remaining_qty -= fill;
                        if (my_ask.remaining_qty == 0) my_ask.active = false;
                    } else {
                        my_ask.queue_ahead -= msg.size;
                    }
                }
            }
        } else if (msg.type == LobsterEventType::PartialCancel ||
                   msg.type == LobsterEventType::Deletion) {
            // Cancellations ahead of us at our price level proportionally advance our queue position.
            if (msg.side == Side::Bid && my_bid.active && msg.price_ticks == my_bid.price_ticks &&
                my_bid.queue_ahead > 0) {
                const Qty lvl_vol = book.volume_at_price(Side::Bid, my_bid.price_ticks);
                if (lvl_vol > 0) {
                    const Qty advance =
                        static_cast<Qty>((static_cast<double>(my_bid.queue_ahead) /
                                          static_cast<double>(lvl_vol)) *
                                         static_cast<double>(msg.size));
                    my_bid.queue_ahead =
                        (advance >= my_bid.queue_ahead) ? 0 : (my_bid.queue_ahead - advance);
                }
            } else if (msg.side == Side::Ask && my_ask.active &&
                       msg.price_ticks == my_ask.price_ticks && my_ask.queue_ahead > 0) {
                const Qty lvl_vol = book.volume_at_price(Side::Ask, my_ask.price_ticks);
                if (lvl_vol > 0) {
                    const Qty advance =
                        static_cast<Qty>((static_cast<double>(my_ask.queue_ahead) /
                                          static_cast<double>(lvl_vol)) *
                                         static_cast<double>(msg.size));
                    my_ask.queue_ahead =
                        (advance >= my_ask.queue_ahead) ? 0 : (my_ask.queue_ahead - advance);
                }
            }
        }

        // 2. Apply exchange message to our C++20 matching engine and maintain L10 horizon
        replayer.apply_message(msg);
        const size_t snap_depth =
            std::max(snapshots[i].bids.size(), snapshots[i].asks.size());
        replayer.sync_truncation_boundary(snapshots[i], snap_depth);

        // 3. Check if opposite best price swept cleanly through our live resting quote
        const TopOfBook tob = book.top_of_book();
        if (tob.has_both()) {
            if (my_bid.active &&
                msg.timestamp_ns >= my_bid.placed_ns + local_cfg.min_quote_age_ns &&
                tob.best_ask <= my_bid.price_ticks) {
                execute_maker_fill(Side::Bid, my_bid.price_ticks, my_bid.remaining_qty);
                my_bid.active = false;
            }
            if (my_ask.active &&
                msg.timestamp_ns >= my_ask.placed_ns + local_cfg.min_quote_age_ns &&
                tob.best_bid >= my_ask.price_ticks) {
                execute_maker_fill(Side::Ask, my_ask.price_ticks, my_ask.remaining_qty);
                my_ask.active = false;
            }
        }

        // 4. Refresh quotes on cadence or after a fill
        if (!my_bid.active || !my_ask.active ||
            (msg.timestamp_ns >= last_quote_ns + local_cfg.quote_refresh_ns)) {
            last_qd = refresh_quotes(msg.timestamp_ns, msg.time_sec);
        }

        // 5. Sample time-series metrics
        if (tob.has_both() &&
            (last_sample_sec < 0.0 ||
             (msg.time_sec - last_sample_sec) >= local_cfg.sample_interval_sec)) {
            const double bid_d = static_cast<double>(tob.best_bid) / local_cfg.price_scale;
            const double ask_d = static_cast<double>(tob.best_ask) / local_cfg.price_scale;
            const double mid_d = 0.5 * (bid_d + ask_d);
            const double micro_d = book.micro_price_ticks() / local_cfg.price_scale;
            const double gross_pnl = cash + static_cast<double>(inventory_shares) * mid_d;
            const double net_pnl = gross_pnl - cumulative_fees;

            TimeSeriesPoint pt{};
            pt.time_sec = msg.time_sec;
            pt.mid_price = mid_d;
            pt.micro_price = micro_d;
            pt.reservation_price = last_qd.reservation_price;
            pt.quoted_bid =
                my_bid.active ? (static_cast<double>(my_bid.price_ticks) / local_cfg.price_scale)
                              : bid_d;
            pt.quoted_ask =
                my_ask.active ? (static_cast<double>(my_ask.price_ticks) / local_cfg.price_scale)
                              : ask_d;
            pt.quoted_spread = pt.quoted_ask - pt.quoted_bid;
            pt.market_spread = ask_d - bid_d;
            pt.obi = last_qd.obi;
            pt.inventory_lots = inventory_shares / static_cast<int64_t>(local_cfg.lot_size);
            pt.inventory_shares = inventory_shares;
            pt.cash = cash;
            pt.gross_pnl = gross_pnl;
            pt.net_pnl = net_pnl;
            pt.cumulative_fees = cumulative_fees;
            res.series.push_back(pt);
            last_sample_sec = msg.time_sec;
        }
    }

    // Record terminal inventory before EOD mark-to-market / liquidation cost
    const TopOfBook final_tob = book.top_of_book();
    double final_mid = 0.0;
    if (final_tob.has_both()) {
        final_mid = 0.5 * (static_cast<double>(final_tob.best_bid) +
                           static_cast<double>(final_tob.best_ask)) /
                    local_cfg.price_scale;
    } else if (!res.series.empty()) {
        final_mid = res.series.back().mid_price;
    }

    const int64_t terminal_lots = inventory_shares / static_cast<int64_t>(local_cfg.lot_size);

    // Apply realistic end-of-session taker liquidation cost for any residual inventory
    double eod_liquidation_fee = 0.0;
    double eod_half_spread_cost = 0.0;
    if (inventory_shares != 0 && final_tob.has_both()) {
        const Qty abs_sh = static_cast<Qty>(std::abs(inventory_shares));
        eod_liquidation_fee = local_cfg.taker_fee_per_share * static_cast<double>(abs_sh);
        const double half_sp =
            0.5 * static_cast<double>(final_tob.best_ask - final_tob.best_bid) /
            local_cfg.price_scale;
        eod_half_spread_cost = half_sp * static_cast<double>(abs_sh);
    }

    const double gross_final =
        cash + static_cast<double>(inventory_shares) * final_mid - eod_half_spread_cost;
    const double total_fees_final = cumulative_fees + eod_liquidation_fee;
    const double net_final = gross_final - total_fees_final;

    // Compute intraday Sharpe ratio (on 1-minute PnL increments, annualized to 252 trading days)
    double sharpe_net = 0.0;
    double sharpe_gross = 0.0;
    double max_dd = 0.0;
    double inv_std = 0.0;

    if (res.series.size() >= 2) {
        double peak = res.series.front().net_pnl;
        double sum_inv = 0.0;
        for (const auto& pt : res.series) {
            peak = std::max(peak, pt.net_pnl);
            max_dd = std::max(max_dd, peak - pt.net_pnl);
            sum_inv += static_cast<double>(pt.inventory_lots);
        }
        const double mean_inv = sum_inv / static_cast<double>(res.series.size());
        double var_inv = 0.0;
        for (const auto& pt : res.series) {
            const double d = static_cast<double>(pt.inventory_lots) - mean_inv;
            var_inv += d * d;
        }
        inv_std = std::sqrt(var_inv / static_cast<double>(res.series.size()));

        // Aggregate PnL into fixed 60-second buckets (or 15-second buckets for short episodes)
        const double total_dur = res.series.back().time_sec - res.series.front().time_sec;
        const double bucket_sec = (total_dur >= 3600.0) ? 60.0 : 15.0;
        std::vector<double> d_net;
        std::vector<double> d_gross;
        double bucket_start_t = res.series.front().time_sec;
        double prev_net = res.series.front().net_pnl;
        double prev_gross = res.series.front().gross_pnl;

        for (size_t i = 1; i < res.series.size(); ++i) {
            if (res.series[i].time_sec - bucket_start_t >= bucket_sec ||
                i + 1 == res.series.size()) {
                d_net.push_back(res.series[i].net_pnl - prev_net);
                d_gross.push_back(res.series[i].gross_pnl - prev_gross);
                prev_net = res.series[i].net_pnl;
                prev_gross = res.series[i].gross_pnl;
                bucket_start_t = res.series[i].time_sec;
            }
        }

        auto calc_sharpe = [&](const std::vector<double>& rets) -> double {
            if (rets.size() < 2) return 0.0;
            const double mean =
                std::accumulate(rets.begin(), rets.end(), 0.0) / static_cast<double>(rets.size());
            double sq = 0.0;
            for (double r : rets) {
                sq += (r - mean) * (r - mean);
            }
            const double sd = std::sqrt(sq / static_cast<double>(rets.size() - 1));
            if (sd <= 1e-12) return 0.0;
            const double buckets_per_year = 252.0 * (23400.0 / bucket_sec);
            return (mean / sd) * std::sqrt(buckets_per_year);
        };

        sharpe_net = calc_sharpe(d_net);
        sharpe_gross = calc_sharpe(d_gross);
    }

    res.summary.gross_pnl = gross_final;
    res.summary.net_pnl = net_final;
    res.summary.total_fees = total_fees_final;
    res.summary.annualized_sharpe_net = sharpe_net;
    res.summary.annualized_sharpe_gross = sharpe_gross;
    res.summary.max_drawdown_net = max_dd;
    res.summary.inventory_std_lots = inv_std;
    res.summary.terminal_inventory_lots = terminal_lots;
    res.summary.max_abs_inventory_lots = max_abs_inv_lots;
    res.summary.mean_quoted_spread =
        spread_obs > 0 ? (spread_sum / static_cast<double>(spread_obs)) : 0.0;
    res.summary.bid_fills = bid_fills;
    res.summary.ask_fills = ask_fills;
    res.summary.total_shares_traded = total_shares;
    res.summary.turnover_dollars = turnover;

    return res;
}

}  // namespace lob
