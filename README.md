# Limit Order Book Matching Engine & Optimal Market-Making Simulator

[![CI: Build, Test, Replay & Benchmark](https://github.com/AbdulmujeebLeasu/limit-order-book-market-maker/actions/workflows/ci.yml/badge.svg)](https://github.com/AbdulmujeebLeasu/limit-order-book-market-maker/actions/workflows/ci.yml)

A high-performance **C++20 Limit Order Book (LOB) matching engine**, **LOBSTER Level 3 market data replayer & RDTSCP micro-benchmark suite**, and **event-driven Avellaneda–Stoikov optimal market-making simulator** with micro-price / multi-level Order Book Imbalance (OBI) adverse-selection skew and realistic maker–taker fee modeling.

---

## Architecture & Highlights

### Phase 1: Core C++20 Matching Engine (`include/lob/`, `src/order_book.cpp`)
- **Fixed-Size Integer-Tick `Order` Nodes:** `alignas(64)` single-cache-line `Order` struct (`sizeof(Order) == 64`) storing prices exclusively as integer `int64_t` ticks (never `double`).
- **Zero-Allocation Hot Path:** Pre-allocated contiguous slab/pool allocator (`OrderSlabAllocator` backed by `std::vector<Order>` + intrusive free-list) paired with a pre-allocated open-addressing flat hash map (`FlatOrderMap` using SplitMix64 hashing + tombstone-free backward-shift deletion) for $O(1)$ cancel/modify lookup.
- **$O(1)$ Price-Level Ladder & FIFO Priority:** Direct-indexed flat tick ladder with a 2-level C++20 `<bit>` hierarchical bitset (`std::countl_zero` / `std::countr_zero`) for $O(1)$ best-bid / best-ask maintenance, intrusive doubly-linked FIFO order queues per price level, and transparent overflow maps for arbitrary out-of-band ticks.
- **Full Order Lifecycle & GoogleTest Suite (`tests/`):** Supports `AddLimit`, `AddMarket`, `Cancel`, `Reduce`, and `Modify` (preserving FIFO priority on quantity decreases at the same price; losing priority on quantity increases or price changes). Verified by 16 GoogleTest cases including partial fills, multi-level sweeps, crossed-book edge cases, empty-book handling, 30,000-op differential hash-map fuzzing, and 50,000-op randomized structural invariant stress tests.

### Phase 2: LOBSTER Level 3 Replay & Micro-Benchmarking (`src/lobster_parser.cpp`, `src/replay_main.cpp`, `src/bench_main.cpp`)
- **Zero-Copy-Style C++ LOBSTER Parser:** Streams NASDAQ TotalView-ITCH LOBSTER Level 3 message/orderbook CSV feeds (`AAPL`, `AMZN`, `MSFT` — 1.34M real exchange messages) via `std::from_chars` and verifies live top-of-book state against LOBSTER reference snapshots.
- **Sub-Nanosecond Latency Micro-Benchmark:** Compiled with `-O3 -march=native`, measuring per-message latency with calibrated `rdtscp` (timer-overhead subtracted) cross-checked against `std::chrono::steady_clock` batch throughput, reporting p50, p90, p99, and p99.9 latencies.

### Phase 3: Avellaneda–Stoikov Market Maker & Micro-Price / OBI Signals (`src/market_maker.cpp`, `src/backtest_main.cpp`, `scripts/analyze_backtest.py`)
- **Empirical Calibration:** Estimates intraday volatility $\hat{\sigma}$ from 1-second mid-price grids and fits order-arrival intensity $\lambda(\delta) = A e^{-\kappa \delta}$ via both Maximum Likelihood Estimation (MLE) and log-linear OLS regression on observed execution depths.
- **Optimal Quoting & Inventory Control:**
  $$r(s_{\text{eff}}, q, t) = s_{\text{eff}} - q \gamma \sigma^2 (T - t), \qquad \delta^a + \delta^b = \gamma \sigma^2 (T - t) + \frac{2}{\gamma} \ln\!\left(1 + \frac{\gamma}{\kappa}\right)$$
  augmented with volume-weighted micro-price and exponentially decayed 5-level Order Book Imbalance ($\text{OBI}_5$) skew to shift quotes away from toxic adverse flow.
- **Event-Driven Backtest:** Replays real LOBSTER Level 3 streams through the C++20 matching engine with queue-position fill modeling, minimum order-entry latency, and realistic NASDAQ Tier-1 maker–taker fee tiers (`-$0.0020/sh` maker rebate, `+$0.0030/sh` taker fee), comparing **Symmetric Fixed-Spread**, **Avellaneda–Stoikov**, and **Avellaneda–Stoikov + Micro-Price/OBI**.

---

## Build & Run

```bash
# 1. Configure & build Release binaries with -O3 -march=native
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# 2. Run GoogleTest suite
ctest --test-dir build --output-on-failure

# 3. Download official LOBSTER L3 sample datasets (AAPL, AMZN, MSFT)
python3 scripts/download_lobster.py --symbols AAPL AMZN MSFT --out-dir data

# 4. Verify LOBSTER Level 3 replay against reference snapshots
./build/lob_replay \
  data/AAPL_2012-06-21_34200000_57600000_message_10.csv \
  data/AAPL_2012-06-21_34200000_57600000_orderbook_10.csv 10

# 5. Run latency micro-benchmark (1M synthetic + 400k AAPL LOBSTER L3)
./build/lob_bench \
  --synth-msgs 1000000 \
  --lobster-msg data/AAPL_2012-06-21_34200000_57600000_message_10.csv \
  --lobster-book data/AAPL_2012-06-21_34200000_57600000_orderbook_10.csv \
  --symbol AAPL --levels 10 --out-json results/latency_benchmark.json

# 6. Run event-driven market-making backtests & generate plots
./build/lob_backtest \
  --msg data/AAPL_2012-06-21_34200000_57600000_message_10.csv \
  --book data/AAPL_2012-06-21_34200000_57600000_orderbook_10.csv \
  --symbol AAPL --levels 10 --out-dir results
python3 scripts/analyze_backtest.py --symbols AAPL AMZN MSFT --data-dir data --results-dir results
```

---

## Verified Benchmarks & Backtest Results

*(Populated automatically from verified CI benchmark & backtest artifacts.)*
