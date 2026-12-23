#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#define LOB_HAS_RDTSC 1
#else
#define LOB_HAS_RDTSC 0
#endif

#include "lob/lobster_parser.hpp"
#include "lob/order_book.hpp"

namespace {

inline uint64_t read_tsc_start() noexcept {
#if LOB_HAS_RDTSC
    unsigned int aux = 0;
    return __rdtscp(&aux);
#else
    return static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

inline uint64_t read_tsc_end() noexcept {
#if LOB_HAS_RDTSC
    unsigned int aux = 0;
    return __rdtscp(&aux);
#else
    return static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

// Calibrates TSC cycles per nanosecond against std::chrono::steady_clock.
double calibrate_tsc_cycles_per_ns() {
#if LOB_HAS_RDTSC
    std::vector<double> ratios;
    for (int trial = 0; trial < 5; ++trial) {
        const auto t0 = std::chrono::steady_clock::now();
        const uint64_t c0 = read_tsc_start();
        while (std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t0)
                   .count() < 40) {
            // Busy spin for clean calibration
        }
        const uint64_t c1 = read_tsc_end();
        const auto t1 = std::chrono::steady_clock::now();
        const double ns =
            static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        if (ns > 0.0 && c1 > c0) {
            ratios.push_back(static_cast<double>(c1 - c0) / ns);
        }
    }
    std::sort(ratios.begin(), ratios.end());
    return ratios.empty() ? 1.0 : ratios[ratios.size() / 2];
#else
    return 1.0;
#endif
}

// Measures median back-to-back RDTSCP timer overhead in cycles.
uint64_t calibrate_tsc_overhead() {
    std::vector<uint64_t> samples;
    samples.reserve(10'000);
    for (int i = 0; i < 10'000; ++i) {
        const uint64_t c0 = read_tsc_start();
        const uint64_t c1 = read_tsc_end();
        if (c1 >= c0) {
            samples.push_back(c1 - c0);
        }
    }
    if (samples.empty()) return 0ULL;
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

struct LatencyReport {
    std::string label;
    size_t count{0};
    double mean_ns{0.0};
    double p50_ns{0.0};
    double p90_ns{0.0};
    double p99_ns{0.0};
    double p999_ns{0.0};
    double steady_mean_ns{0.0};
    double throughput_mops{0.0};
    size_t peak_orders{0};
};

LatencyReport summarize_latencies(const std::string& label,
                                  std::vector<uint64_t>& raw_cycles,
                                  double cycles_per_ns,
                                  double steady_total_ns,
                                  size_t peak_orders) {
    LatencyReport r{};
    r.label = label;
    r.count = raw_cycles.size();
    r.peak_orders = peak_orders;
    if (raw_cycles.empty()) {
        return r;
    }

    const double sum_cycles =
        std::accumulate(raw_cycles.begin(), raw_cycles.end(), 0.0);
    r.mean_ns = (sum_cycles / static_cast<double>(raw_cycles.size())) / cycles_per_ns;

    std::sort(raw_cycles.begin(), raw_cycles.end());
    auto pct = [&](double q) -> double {
        const size_t idx = std::min(
            raw_cycles.size() - 1,
            static_cast<size_t>(q * static_cast<double>(raw_cycles.size())));
        return static_cast<double>(raw_cycles[idx]) / cycles_per_ns;
    };

    r.p50_ns = pct(0.50);
    r.p90_ns = pct(0.90);
    r.p99_ns = pct(0.99);
    r.p999_ns = pct(0.999);
    r.steady_mean_ns = steady_total_ns / static_cast<double>(raw_cycles.size());
    r.throughput_mops =
        (static_cast<double>(raw_cycles.size()) / (steady_total_ns * 1e-9)) / 1e6;
    return r;
}

void print_report(const LatencyReport& r) {
    std::cout << std::fixed << std::setprecision(1);
    std::cout << "\n=== Latency Benchmark: " << r.label << " ===\n";
    std::cout << "Messages measured        : " << r.count << "\n";
    std::cout << "Median (p50) latency     : " << r.p50_ns << " ns\n";
    std::cout << "p90 latency              : " << r.p90_ns << " ns\n";
    std::cout << "p99 latency              : " << r.p99_ns << " ns\n";
    std::cout << "p99.9 latency            : " << r.p999_ns << " ns\n";
    std::cout << "Mean (rdtsc) latency     : " << r.mean_ns << " ns\n";
    std::cout << "Mean (steady_clock)      : " << r.steady_mean_ns << " ns\n";
    std::cout << std::setprecision(2);
    std::cout << "Sustained throughput     : " << r.throughput_mops << " M msgs/sec\n";
    std::cout << "Peak resting orders      : " << r.peak_orders << "\n";
}

enum class SynthOp : uint8_t { AddLimit, AddMarket, Cancel, Modify };

struct SynthMsg {
    SynthOp op;
    lob::OrderId id;
    lob::Side side;
    lob::PriceTicks price;
    lob::Qty qty;
    lob::Timestamp ts;
};

LatencyReport run_synthetic_benchmark(size_t num_msgs,
                                      double cycles_per_ns,
                                      uint64_t tsc_overhead) {
    lob::OrderBookConfig cfg{};
    cfg.max_orders = 131'072;
    cfg.order_map_capacity = 262'144;
    cfg.ladder_min_tick = 50000;
    cfg.ladder_size = 65'536;
    cfg.ladder_tick_stride = 1;

    // Pre-generate realistic order flow offline (outside timed loop).
    std::mt19937_64 rng(42);
    std::normal_distribution<double> px_offset(0.0, 12.0);
    std::uniform_int_distribution<int> qty_dist(1, 10);
    std::uniform_real_distribution<double> u01(0.0, 1.0);

    std::vector<SynthMsg> stream;
    stream.reserve(num_msgs);
    std::vector<lob::OrderId> live_ids;
    live_ids.reserve(num_msgs / 2);

    lob::OrderId next_id = 1;
    lob::PriceTicks mid = 80'000;

    for (size_t i = 0; i < num_msgs; ++i) {
        if ((i % 2000) == 0 && i > 0) {
            mid += (u01(rng) < 0.5) ? -1 : 1;
        }
        const double r = u01(rng);
        const lob::Timestamp ts = static_cast<lob::Timestamp>(i + 1) * 1000ULL;

        if (live_ids.size() < 200 || r < 0.52) {
            const lob::Side side = (u01(rng) < 0.5) ? lob::Side::Bid : lob::Side::Ask;
            const int off = static_cast<int>(std::abs(px_offset(rng)));
            // 10% aggressive crossing limits, 90% passive resting limits
            lob::PriceTicks px = (side == lob::Side::Bid) ? (mid - 1 - off) : (mid + 1 + off);
            if (u01(rng) < 0.10) {
                px = (side == lob::Side::Bid) ? (mid + 2) : (mid - 2);
            }
            const lob::OrderId id = next_id++;
            stream.push_back(SynthMsg{SynthOp::AddLimit, id, side, px,
                                      static_cast<lob::Qty>(qty_dist(rng) * 100), ts});
            live_ids.push_back(id);
        } else if (r < 0.84) {
            const size_t pick = static_cast<size_t>(rng() % live_ids.size());
            const lob::OrderId id = live_ids[pick];
            live_ids[pick] = live_ids.back();
            live_ids.pop_back();
            stream.push_back(SynthMsg{SynthOp::Cancel, id, lob::Side::Bid, 0, 0, ts});
        } else if (r < 0.94) {
            const size_t pick = static_cast<size_t>(rng() % live_ids.size());
            const lob::OrderId id = live_ids[pick];
            const lob::Side side = (u01(rng) < 0.5) ? lob::Side::Bid : lob::Side::Ask;
            const lob::PriceTicks px =
                (side == lob::Side::Bid) ? (mid - 2) : (mid + 2);
            stream.push_back(SynthMsg{SynthOp::Modify, id, side, px,
                                      static_cast<lob::Qty>(qty_dist(rng) * 100), ts});
        } else {
            const lob::Side side = (u01(rng) < 0.5) ? lob::Side::Bid : lob::Side::Ask;
            stream.push_back(SynthMsg{SynthOp::AddMarket, next_id++, side, 0,
                                      static_cast<lob::Qty>(qty_dist(rng) * 50), ts});
        }
    }

    lob::OrderBook book(cfg);
    // Warmup run (first 50k messages)
    const size_t warmup = std::min<size_t>(50'000, stream.size() / 5);
    for (size_t i = 0; i < warmup; ++i) {
        const auto& m = stream[i];
        switch (m.op) {
            case SynthOp::AddLimit:
                book.add_limit(m.id, m.side, m.price, m.qty, m.ts);
                break;
            case SynthOp::AddMarket:
                book.add_market(m.id, m.side, m.qty, m.ts);
                break;
            case SynthOp::Cancel:
                book.cancel(m.id);
                break;
            case SynthOp::Modify:
                book.modify(m.id, m.price, m.qty, m.ts);
                break;
        }
    }
    book.clear();

    // Timed per-message run
    std::vector<uint64_t> cycles;
    cycles.resize(stream.size());

    const auto wall_t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < stream.size(); ++i) {
        const auto& m = stream[i];
        const uint64_t c0 = read_tsc_start();
        switch (m.op) {
            case SynthOp::AddLimit:
                book.add_limit(m.id, m.side, m.price, m.qty, m.ts);
                break;
            case SynthOp::AddMarket:
                book.add_market(m.id, m.side, m.qty, m.ts);
                break;
            case SynthOp::Cancel:
                book.cancel(m.id);
                break;
            case SynthOp::Modify:
                book.modify(m.id, m.price, m.qty, m.ts);
                break;
        }
        const uint64_t c1 = read_tsc_end();
        const uint64_t raw = (c1 > c0) ? (c1 - c0) : 0ULL;
        cycles[i] = (raw > tsc_overhead) ? (raw - tsc_overhead) : 1ULL;
    }
    const auto wall_t1 = std::chrono::steady_clock::now();

    // Also measure tight batch steady_clock throughput (without per-msg rdtscp overhead)
    book.clear();
    const auto batch_t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < stream.size(); ++i) {
        const auto& m = stream[i];
        switch (m.op) {
            case SynthOp::AddLimit:
                book.add_limit(m.id, m.side, m.price, m.qty, m.ts);
                break;
            case SynthOp::AddMarket:
                book.add_market(m.id, m.side, m.qty, m.ts);
                break;
            case SynthOp::Cancel:
                book.cancel(m.id);
                break;
            case SynthOp::Modify:
                book.modify(m.id, m.price, m.qty, m.ts);
                break;
        }
    }
    const auto batch_t1 = std::chrono::steady_clock::now();
    (void)wall_t0;
    (void)wall_t1;
    const double batch_ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(batch_t1 - batch_t0).count());

    return summarize_latencies("Synthetic Mixed Workload (AddLimit/AddMarket/Cancel/Modify)",
                               cycles, cycles_per_ns, batch_ns, book.slab_peak_in_use());
}

LatencyReport run_lobster_benchmark(const std::string& msg_path,
                                    const std::string& book_path,
                                    size_t levels,
                                    const std::string& symbol,
                                    double cycles_per_ns,
                                    uint64_t tsc_overhead) {
    auto messages = lob::LobsterParser::load_messages(msg_path);
    auto snapshots = lob::LobsterParser::load_orderbook(book_path, levels, 1);

    lob::PriceTicks anchor = 0;
    if (!snapshots.empty() && !snapshots[0].bids.empty() && !snapshots[0].asks.empty()) {
        anchor = (snapshots[0].bids[0].price_ticks + snapshots[0].asks[0].price_ticks) / 2;
    }
    const lob::PriceTicks stride = 100;
    const size_t ladder_size = 65'536;
    const lob::PriceTicks min_tick =
        std::max<lob::PriceTicks>(0, ((anchor / stride) - static_cast<lob::PriceTicks>(ladder_size / 2)) * stride);

    lob::OrderBookConfig cfg{};
    cfg.max_orders = 131'072;
    cfg.order_map_capacity = 262'144;
    cfg.ladder_min_tick = min_tick;
    cfg.ladder_size = ladder_size;
    cfg.ladder_tick_stride = stride;

    lob::OrderBook book(cfg);
    lob::LobsterReplayer replayer(book);

    // Warmup pass
    if (!snapshots.empty()) {
        replayer.seed_initial_snapshot(snapshots[0], &messages[0]);
    }
    for (size_t i = 1; i < messages.size(); ++i) {
        replayer.apply_message(messages[i]);
    }

    // Per-message rdtscp latency measurement
    if (!snapshots.empty()) {
        replayer.seed_initial_snapshot(snapshots[0], &messages[0]);
    }
    std::vector<uint64_t> cycles(messages.size() > 1 ? messages.size() - 1 : 0);
    for (size_t i = 1; i < messages.size(); ++i) {
        const uint64_t c0 = read_tsc_start();
        replayer.apply_message(messages[i]);
        const uint64_t c1 = read_tsc_end();
        const uint64_t raw = (c1 > c0) ? (c1 - c0) : 0ULL;
        cycles[i - 1] = (raw > tsc_overhead) ? (raw - tsc_overhead) : 1ULL;
    }
    const size_t peak_orders = book.slab_peak_in_use();

    // Pure steady_clock batch throughput pass (no per-message fence overhead)
    if (!snapshots.empty()) {
        replayer.seed_initial_snapshot(snapshots[0], &messages[0]);
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 1; i < messages.size(); ++i) {
        replayer.apply_message(messages[i]);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double batch_ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

    return summarize_latencies("LOBSTER Level 3 Replay (" + symbol + ")",
                               cycles, cycles_per_ns, batch_ns, peak_orders);
}

}  // namespace

int main(int argc, char** argv) {
    size_t synth_msgs = 1'000'000;
    std::string lobster_msg;
    std::string lobster_book;
    std::string symbol = "AAPL";
    size_t levels = 10;
    std::string out_json;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--synth-msgs" && i + 1 < argc) {
            synth_msgs = static_cast<size_t>(std::stoull(argv[++i]));
        } else if (arg == "--lobster-msg" && i + 1 < argc) {
            lobster_msg = argv[++i];
        } else if (arg == "--lobster-book" && i + 1 < argc) {
            lobster_book = argv[++i];
        } else if (arg == "--symbol" && i + 1 < argc) {
            symbol = argv[++i];
        } else if (arg == "--levels" && i + 1 < argc) {
            levels = static_cast<size_t>(std::stoul(argv[++i]));
        } else if (arg == "--out-json" && i + 1 < argc) {
            out_json = argv[++i];
        }
    }

    const double cycles_per_ns = calibrate_tsc_cycles_per_ns();
    const uint64_t tsc_overhead = calibrate_tsc_overhead();
    std::cout << std::fixed << std::setprecision(4);
    std::cout << "Calibrated TSC frequency : " << cycles_per_ns << " GHz\n";
    std::cout << "RDTSCP timer overhead    : " << (static_cast<double>(tsc_overhead) / cycles_per_ns)
              << " ns (" << tsc_overhead << " cycles)\n";

    std::vector<LatencyReport> reports;
    reports.push_back(run_synthetic_benchmark(synth_msgs, cycles_per_ns, tsc_overhead));
    print_report(reports.back());

    if (!lobster_msg.empty() && !lobster_book.empty()) {
        reports.push_back(run_lobster_benchmark(lobster_msg, lobster_book, levels, symbol,
                                                cycles_per_ns, tsc_overhead));
        print_report(reports.back());
    }

    if (!out_json.empty()) {
        std::ofstream ofs(out_json);
        ofs << std::fixed << std::setprecision(2);
        ofs << "{\n  \"tsc_ghz\": " << cycles_per_ns << ",\n  \"benchmarks\": [\n";
        for (size_t i = 0; i < reports.size(); ++i) {
            const auto& r = reports[i];
            ofs << "    {\n"
                << "      \"label\": \"" << r.label << "\",\n"
                << "      \"messages\": " << r.count << ",\n"
                << "      \"p50_ns\": " << r.p50_ns << ",\n"
                << "      \"p90_ns\": " << r.p90_ns << ",\n"
                << "      \"p99_ns\": " << r.p99_ns << ",\n"
                << "      \"p999_ns\": " << r.p999_ns << ",\n"
                << "      \"mean_rdtsc_ns\": " << r.mean_ns << ",\n"
                << "      \"mean_steady_ns\": " << r.steady_mean_ns << ",\n"
                << "      \"throughput_mops\": " << r.throughput_mops << ",\n"
                << "      \"peak_orders\": " << r.peak_orders << "\n"
                << "    }" << (i + 1 < reports.size() ? "," : "") << "\n";
        }
        ofs << "  ]\n}\n";
        std::cout << "\nSaved benchmark JSON to: " << out_json << "\n";
    }

    return 0;
}
