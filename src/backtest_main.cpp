#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

#include "lob/lobster_parser.hpp"
#include "lob/market_maker.hpp"

namespace {

void write_timeseries_csv(const std::string& path,
                          const std::vector<lob::TimeSeriesPoint>& series) {
    std::ofstream ofs(path);
    ofs << "time_sec,mid_price,micro_price,reservation_price,quoted_bid,quoted_ask,"
           "quoted_spread,market_spread,obi,inventory_lots,inventory_shares,cash,"
           "gross_pnl,net_pnl,cumulative_fees\n";
    ofs << std::fixed << std::setprecision(6);
    for (const auto& pt : series) {
        ofs << pt.time_sec << "," << pt.mid_price << "," << pt.micro_price << ","
            << pt.reservation_price << "," << pt.quoted_bid << "," << pt.quoted_ask << ","
            << pt.quoted_spread << "," << pt.market_spread << "," << pt.obi << ","
            << pt.inventory_lots << "," << pt.inventory_shares << "," << pt.cash << ","
            << pt.gross_pnl << "," << pt.net_pnl << "," << pt.cumulative_fees << "\n";
    }
}

void write_summary_block(std::ostream& os, const lob::BacktestSummary& s) {
    os << "      \"strategy\": \"" << s.strategy_name << "\",\n"
       << "      \"gross_pnl\": " << s.gross_pnl << ",\n"
       << "      \"net_pnl\": " << s.net_pnl << ",\n"
       << "      \"total_fees\": " << s.total_fees << ",\n"
       << "      \"annualized_sharpe_net\": " << s.annualized_sharpe_net << ",\n"
       << "      \"annualized_sharpe_gross\": " << s.annualized_sharpe_gross << ",\n"
       << "      \"max_drawdown_net\": " << s.max_drawdown_net << ",\n"
       << "      \"inventory_std_lots\": " << s.inventory_std_lots << ",\n"
       << "      \"terminal_inventory_lots\": " << s.terminal_inventory_lots << ",\n"
       << "      \"max_abs_inventory_lots\": " << s.max_abs_inventory_lots << ",\n"
       << "      \"mean_quoted_spread\": " << s.mean_quoted_spread << ",\n"
       << "      \"bid_fills\": " << s.bid_fills << ",\n"
       << "      \"ask_fills\": " << s.ask_fills << ",\n"
       << "      \"total_shares_traded\": " << s.total_shares_traded << ",\n"
       << "      \"turnover_dollars\": " << s.turnover_dollars << "\n";
}

double sample_std(const std::vector<double>& v) {
    if (v.size() < 2) return 0.0;
    const double mean = std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    double sq = 0.0;
    for (double x : v) {
        sq += (x - mean) * (x - mean);
    }
    return std::sqrt(sq / static_cast<double>(v.size() - 1));
}

}  // namespace

int main(int argc, char** argv) {
    std::string msg_path;
    std::string book_path;
    std::string symbol = "AAPL";
    std::string out_dir = "results";
    size_t levels = 10;
    double gamma = -1.0;  // Auto-calibrated if <= 0
    double horizon_sec = 900.0;  // 15-minute rolling risk horizon
    double episode_sec = 900.0;  // 15-minute evaluation episodes
    double maker_fee = -0.0020;  // NASDAQ Tier 1 rebate ($-0.0020/share)
    double taker_fee = 0.0030;   // NASDAQ Tier 1 taker fee ($0.0030/share)

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--msg" && i + 1 < argc) msg_path = argv[++i];
        else if (arg == "--book" && i + 1 < argc) book_path = argv[++i];
        else if (arg == "--symbol" && i + 1 < argc) symbol = argv[++i];
        else if (arg == "--out-dir" && i + 1 < argc) out_dir = argv[++i];
        else if (arg == "--levels" && i + 1 < argc) levels = static_cast<size_t>(std::stoul(argv[++i]));
        else if (arg == "--gamma" && i + 1 < argc) gamma = std::stod(argv[++i]);
        else if (arg == "--horizon-sec" && i + 1 < argc) horizon_sec = std::stod(argv[++i]);
        else if (arg == "--episode-sec" && i + 1 < argc) episode_sec = std::stod(argv[++i]);
        else if (arg == "--maker-fee" && i + 1 < argc) maker_fee = std::stod(argv[++i]);
        else if (arg == "--taker-fee" && i + 1 < argc) taker_fee = std::stod(argv[++i]);
    }

    if (msg_path.empty() || book_path.empty()) {
        std::cerr << "Usage: lob_backtest --msg <message.csv> --book <orderbook.csv> "
                     "[--symbol AAPL] [--levels 10] [--out-dir results]\n";
        return 1;
    }

    std::filesystem::create_directories(out_dir);

    auto messages = lob::LobsterParser::load_messages(msg_path);
    auto snapshots = lob::LobsterParser::load_orderbook(book_path, levels);
    if (messages.size() < 100 || snapshots.size() < 100) {
        std::cerr << "Error: insufficient LOBSTER data.\n";
        return 1;
    }

    // 1. Calibrate intraday volatility sigma & arrival intensity lambda(delta) = A * exp(-kappa * delta)
    const auto cal = lob::calibrate_from_lobster(messages, snapshots, 10000.0, 1.0);
    const double sigma = cal.sigma_per_sqrt_sec;
    const double kappa = cal.arrival_kappa_mle > 0.1 ? cal.arrival_kappa_mle : cal.arrival_kappa_ols;

    // Scale risk aversion gamma so that 1 lot of inventory shifts the reservation price by
    // ~0.25x mean market spread at half-horizon: keeps quotes on the profitable side of mid
    // at small |q| while aggressively skewing to mean-revert inventory as |q| grows.
    if (gamma <= 0.0) {
        const double target_skew_per_lot = std::max(0.0025, 0.25 * cal.mean_spread_dollars);
        const double var_half_h = std::max(sigma * sigma * (0.5 * horizon_sec), 1e-8);
        gamma = target_skew_per_lot / var_half_h;
        gamma = std::clamp(gamma, 1e-4, 5.0);
    }

    std::cout << std::fixed << std::setprecision(6);
    std::cout << "=== Calibrated Parameters (" << symbol << ") ===\n";
    std::cout << "Mean market spread      : $" << cal.mean_spread_dollars << "\n";
    std::cout << "Volatility sigma        : $" << sigma << " / sqrt(sec)\n";
    std::cout << "Arrival MLE  (A, kappa) : (" << cal.arrival_A_mle << ", " << cal.arrival_kappa_mle << ")\n";
    std::cout << "Arrival OLS  (A, kappa) : (" << cal.arrival_A_ols << ", " << cal.arrival_kappa_ols << ")\n";
    std::cout << "Risk aversion gamma     : " << gamma << " (1/$)\n";
    std::cout << "Horizon tau_max         : " << horizon_sec << " sec\n\n";

    // Build OrderBookConfig centered on the stock's price
    lob::PriceTicks anchor =
        (snapshots[0].bids[0].price_ticks + snapshots[0].asks[0].price_ticks) / 2;
    const lob::PriceTicks stride = 100;
    const size_t ladder_size = 65'536;
    const lob::PriceTicks min_tick =
        std::max<lob::PriceTicks>(0, ((anchor / stride) - static_cast<lob::PriceTicks>(ladder_size / 2)) * stride);

    lob::OrderBookConfig book_cfg{};
    book_cfg.max_orders = 131'072;
    book_cfg.order_map_capacity = 262'144;
    book_cfg.ladder_min_tick = min_tick;
    book_cfg.ladder_size = ladder_size;
    book_cfg.ladder_tick_stride = stride;

    // Shared realistic config across strategies
    lob::MarketMakerConfig base_cfg{};
    base_cfg.price_scale = 10000.0;
    base_cfg.tick_size_ticks = 100;
    base_cfg.lot_size = 100;
    base_cfg.max_inventory_lots = 10;
    base_cfg.sigma = sigma;
    base_cfg.gamma = gamma;
    base_cfg.kappa = kappa;
    base_cfg.max_horizon_sec = horizon_sec;
    base_cfg.micro_price_weight = 0.30;
    base_cfg.obi_skew_weight = 0.25;
    base_cfg.obi_depth = 5;
    base_cfg.obi_decay = 0.50;
    // Apples-to-apples baseline: fixed spread matches the A-S optimal spread at q=0, OBI=0.
    const double as_mid_spread =
        lob::AvellanedaStoikovMaker::optimal_spread(gamma, sigma, kappa, 0.5 * horizon_sec);
    base_cfg.fixed_spread_dollars = as_mid_spread;
    base_cfg.quote_refresh_ns = 100'000'000ULL;
    base_cfg.min_quote_age_ns = 5'000'000ULL;
    base_cfg.use_queue_priority = true;
    base_cfg.maker_fee_per_share = maker_fee;
    base_cfg.taker_fee_per_share = taker_fee;
    base_cfg.sample_interval_sec = 1.0;

    // 2. Full-day backtests for all three strategies
    const std::vector<lob::StrategyMode> modes = {
        lob::StrategyMode::SymmetricFixedSpread,
        lob::StrategyMode::AvellanedaStoikov,
        lob::StrategyMode::AvellanedaStoikovOBI,
    };

    std::vector<lob::BacktestResult> full_results;
    for (auto mode : modes) {
        lob::MarketMakerConfig cfg = base_cfg;
        cfg.mode = mode;
        auto res = lob::run_lobster_backtest(messages, snapshots, cfg, book_cfg);
        const std::string csv_path =
            out_dir + "/" + symbol + "_" + res.summary.strategy_name + "_timeseries.csv";
        write_timeseries_csv(csv_path, res.series);

        std::cout << std::fixed << std::setprecision(2);
        std::cout << "[" << res.summary.strategy_name << "] "
                  << "Net PnL: $" << res.summary.net_pnl
                  << " | Gross PnL: $" << res.summary.gross_pnl
                  << " | Fees: $" << res.summary.total_fees
                  << " | Sharpe(net): " << res.summary.annualized_sharpe_net
                  << " | InvStd: " << res.summary.inventory_std_lots << " lots"
                  << " | TermInv: " << res.summary.terminal_inventory_lots << " lots"
                  << " | Fills: " << (res.summary.bid_fills + res.summary.ask_fills) << "\n";
        full_results.push_back(std::move(res));
    }

    // 3. Multi-episode evaluation (non-overlapping windows of `episode_sec` across the session)
    //    Measures true distribution of terminal inventory q_T and episode PnL/Sharpe!
    std::vector<std::pair<size_t, size_t>> episodes;
    const double t0_session = messages.front().time_sec;
    const double t_end_session = messages.back().time_sec;
    size_t cursor = 0;
    for (double ep_start = t0_session; ep_start + 0.5 * episode_sec < t_end_session;
         ep_start += episode_sec) {
        const double ep_end = ep_start + episode_sec;
        while (cursor < messages.size() && messages[cursor].time_sec < ep_start) {
            ++cursor;
        }
        size_t stop = cursor;
        while (stop < messages.size() && messages[stop].time_sec < ep_end) {
            ++stop;
        }
        if (stop > cursor + 200) {
            episodes.emplace_back(cursor, stop);
        }
        cursor = stop;
    }

    const std::string ep_csv = out_dir + "/" + symbol + "_episodes.csv";
    std::ofstream ep_ofs(ep_csv);
    ep_ofs << "episode,start_sec,end_sec,strategy,net_pnl,gross_pnl,terminal_inv_lots,"
              "inv_std_lots,max_abs_inv_lots,fills,mean_spread\n";
    ep_ofs << std::fixed << std::setprecision(6);

    struct EpAggregate {
        std::string name;
        std::vector<double> net_pnls;
        std::vector<double> gross_pnls;
        std::vector<double> term_invs;
        std::vector<double> inv_stds;
    };
    std::vector<EpAggregate> ep_aggs(modes.size());
    for (size_t m = 0; m < modes.size(); ++m) {
        ep_aggs[m].name = full_results[m].summary.strategy_name;
    }

    for (size_t e = 0; e < episodes.size(); ++e) {
        const auto [s_idx, e_idx] = episodes[e];
        for (size_t m = 0; m < modes.size(); ++m) {
            lob::MarketMakerConfig cfg = base_cfg;
            cfg.mode = modes[m];
            cfg.max_horizon_sec = 0.0;  // Exact (T - t) to episode end!
            cfg.sample_interval_sec = 5.0;
            auto res = lob::run_lobster_backtest(messages, snapshots, cfg, book_cfg, s_idx, e_idx);

            ep_ofs << e << "," << messages[s_idx].time_sec << "," << messages[e_idx - 1].time_sec
                   << "," << res.summary.strategy_name << "," << res.summary.net_pnl << ","
                   << res.summary.gross_pnl << "," << res.summary.terminal_inventory_lots << ","
                   << res.summary.inventory_std_lots << "," << res.summary.max_abs_inventory_lots
                   << "," << (res.summary.bid_fills + res.summary.ask_fills) << ","
                   << res.summary.mean_quoted_spread << "\n";

            ep_aggs[m].net_pnls.push_back(res.summary.net_pnl);
            ep_aggs[m].gross_pnls.push_back(res.summary.gross_pnl);
            ep_aggs[m].term_invs.push_back(static_cast<double>(res.summary.terminal_inventory_lots));
            ep_aggs[m].inv_stds.push_back(res.summary.inventory_std_lots);
        }
    }

    std::cout << "\n=== Multi-Episode (" << episodes.size() << " x "
              << static_cast<int>(episode_sec / 60.0) << "m windows) Summary (" << symbol << ") ===\n";

    // Save consolidated JSON report
    const std::string json_path = out_dir + "/" + symbol + "_backtest_summary.json";
    std::ofstream jofs(json_path);
    jofs << std::fixed << std::setprecision(6);
    jofs << "{\n"
         << "  \"symbol\": \"" << symbol << "\",\n"
         << "  \"messages\": " << messages.size() << ",\n"
         << "  \"calibration\": {\n"
         << "    \"sigma_per_sqrt_sec\": " << sigma << ",\n"
         << "    \"arrival_A_mle\": " << cal.arrival_A_mle << ",\n"
         << "    \"arrival_kappa_mle\": " << cal.arrival_kappa_mle << ",\n"
         << "    \"arrival_A_ols\": " << cal.arrival_A_ols << ",\n"
         << "    \"arrival_kappa_ols\": " << cal.arrival_kappa_ols << ",\n"
         << "    \"mean_market_spread\": " << cal.mean_spread_dollars << ",\n"
         << "    \"gamma\": " << gamma << ",\n"
         << "    \"horizon_sec\": " << horizon_sec << ",\n"
         << "    \"fixed_spread_dollars\": " << base_cfg.fixed_spread_dollars << ",\n"
         << "    \"maker_fee_per_share\": " << maker_fee << ",\n"
         << "    \"taker_fee_per_share\": " << taker_fee << "\n"
         << "  },\n"
         << "  \"full_day\": [\n";
    for (size_t i = 0; i < full_results.size(); ++i) {
        jofs << "    {\n";
        write_summary_block(jofs, full_results[i].summary);
        jofs << "    }" << (i + 1 < full_results.size() ? "," : "") << "\n";
    }
    jofs << "  ],\n"
         << "  \"multi_episode\": {\n"
         << "    \"num_episodes\": " << episodes.size() << ",\n"
         << "    \"episode_sec\": " << episode_sec << ",\n"
         << "    \"strategies\": [\n";

    const double eps_per_year = 252.0 * (23400.0 / episode_sec);
    for (size_t m = 0; m < ep_aggs.size(); ++m) {
        const auto& a = ep_aggs[m];
        const double mean_net =
            a.net_pnls.empty()
                ? 0.0
                : std::accumulate(a.net_pnls.begin(), a.net_pnls.end(), 0.0) /
                      static_cast<double>(a.net_pnls.size());
        const double std_net = sample_std(a.net_pnls);
        const double ep_sharpe =
            (std_net > 1e-12) ? ((mean_net / std_net) * std::sqrt(eps_per_year)) : 0.0;
        const double term_inv_std = sample_std(a.term_invs);
        const double mean_inv_std =
            a.inv_stds.empty()
                ? 0.0
                : std::accumulate(a.inv_stds.begin(), a.inv_stds.end(), 0.0) /
                      static_cast<double>(a.inv_stds.size());

        std::cout << std::fixed << std::setprecision(3);
        std::cout << "[" << a.name << "] Mean Ep Net PnL: $" << mean_net
                  << " | Ep Ann Sharpe: " << ep_sharpe
                  << " | Terminal Inv Std: " << term_inv_std << " lots"
                  << " | Mean Intraday Inv Std: " << mean_inv_std << " lots\n";

        jofs << "      {\n"
             << "        \"strategy\": \"" << a.name << "\",\n"
             << "        \"mean_episode_net_pnl\": " << mean_net << ",\n"
             << "        \"std_episode_net_pnl\": " << std_net << ",\n"
             << "        \"annualized_episode_sharpe\": " << ep_sharpe << ",\n"
             << "        \"terminal_inventory_std_lots\": " << term_inv_std << ",\n"
             << "        \"mean_intraday_inventory_std_lots\": " << mean_inv_std << "\n"
             << "      }" << (m + 1 < ep_aggs.size() ? "," : "") << "\n";
    }
    jofs << "    ]\n  }\n}\n";

    std::cout << "\nSaved summary JSON to: " << json_path << "\n";
    return 0;
}
