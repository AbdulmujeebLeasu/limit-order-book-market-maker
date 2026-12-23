# Limit Order Book Matching Engine & Optimal Market-Making Simulator

[![CI: Build, Test, Replay & Benchmark](https://github.com/AbdulmujeebLeasu/limit-order-book-market-maker/actions/workflows/ci.yml/badge.svg)](https://github.com/AbdulmujeebLeasu/limit-order-book-market-maker/actions/workflows/ci.yml)

A high-performance **C++20 Limit Order Book (LOB) matching engine**, **LOBSTER Level 3 market data replayer & RDTSCP micro-benchmark suite**, and **event-driven Avellaneda–Stoikov optimal market-making simulator** with micro-price / multi-level Order Book Imbalance (OBI) adverse-selection skew and realistic maker–taker fee tiers.

---

## Verified Highlights (CI-Reproducible)

- **Zero-Allocation Hot Path & Sub-50 ns Matching:** **20.0 ns median (p50)** latency on real NASDAQ Level 3 AAPL replay (**35.26 M msgs/sec** sustained throughput) and **30.0 ns median (p50)** on a 1,000,000-message synthetic mixed `AddLimit`/`AddMarket`/`Cancel`/`Modify` workload (**21.77 M msgs/sec**), compiled with GCC C++20 `-O3 -march=native`.
- **100.0000% Exact LOBSTER Top-of-Book Fidelity:** Verified **0 mismatches out of 1,338,901 real NASDAQ TotalView-ITCH Level 3 messages** across `AAPL` (400,390), `AMZN` (269,747), and `MSFT` (668,764) against LOBSTER reference orderbook snapshots.
- **Inventory Control & Adverse-Selection Mitigation:** Avellaneda–Stoikov + micro-price/5-level OBI quoting cuts intraday inventory standard deviation by **84.4%–88.4%** across AAPL, AMZN, and MSFT, reduces 15-minute episode terminal inventory standard deviation by **44.1%** (AAPL) and **60.4%** (AMZN), and cuts full-day net loss on MSFT by **60.5%** (`-$942.11` -> `-$371.84`) under realistic NASDAQ Tier-1 maker–taker fees.

---

## Architecture

### Phase 1: Core C++20 Matching Engine (`include/lob/`, `src/order_book.cpp`)

| Component | Design | Hot-Path Complexity | Heap Allocs |
| :--- | :--- | :---: | :---: |
| `Order` (`types.hpp`) | `alignas(64)` single cache-line node (`sizeof == 64`), integer `int64_t` ticks only (never `double`) | — | 0 |
| `OrderSlabAllocator` (`slab_allocator.hpp`) | Pre-allocated contiguous `std::vector<Order>` + intrusive singly-linked free-list | $O(1)$ alloc/free | 0 |
| `FlatOrderMap` (`flat_order_map.hpp`) | Power-of-two open-addressing flat hash map (`SplitMix64` + tombstone-free backward-shift deletion) | $O(1)$ expected | 0 |
| `PriceLevel` & Tick Ladder (`order_book.hpp`) | Direct-indexed flat tick array + 2-level C++20 `<bit>` hierarchical bitset (`countl_zero` / `countr_zero`) + intrusive doubly-linked FIFO queues + overflow `std::map` fallback | $O(1)$ lookup, best-bid/ask & FIFO unlink | 0 (in-ladder) |

- **Order Operations:** `add_limit`, `add_market` (IOC), `cancel`, `reduce` (FIFO-preserving), `modify` (preserves FIFO time priority on same-price quantity decrease; loses priority & re-matches on quantity increase or price change), and `execute_resting` (for Level 3 replay).
- **GoogleTest Suite (`tests/`):** 16 unit & stress tests verifying slab exhaustion/reuse, 30,000-op differential fuzzing of `FlatOrderMap` vs `std::unordered_map`, partial fills, multi-level sweeps, crossed-book and empty-book edge cases, cancel head/middle/tail, modify priority preservation vs loss, overflow ladder merging, micro-price/OBI math, LOBSTER parser/replayer, and 50,000-op randomized structural invariant checks.

### Phase 2: LOBSTER Level 3 Replay & Latency Micro-Benchmarking (`src/lobster_parser.cpp`, `src/replay_main.cpp`, `src/bench_main.cpp`)

- **Parser & Verifier:** Fast `std::from_chars`-based CSV parser for LOBSTER Level 3 message/orderbook feeds (exact nanosecond timestamps, event types 1–7, dummy sentinel filtering) with Level-10 truncation-boundary maintenance (`sync_truncation_boundary` operates strictly on depth ranks 2–10 so Level 1 Top-of-Book verification is 100% independent).
- **Latency Measurement:** Compiled with `-O3 -march=native`; measures per-message latency via calibrated `rdtscp` (with measured back-to-back timer overhead subtracted) and cross-checks against zero-overhead `std::chrono::steady_clock` batch throughput.

### Phase 3: Avellaneda–Stoikov Market Maker & Micro-Price / OBI Signals (`src/market_maker.cpp`, `src/backtest_main.cpp`, `scripts/analyze_backtest.py`)

- **Calibration:** Estimates intraday arithmetic volatility $\hat{\sigma}$ (`$/sqrt(sec)`) on a 1-second mid-price grid and fits order-arrival intensity $\lambda(\delta) = A e^{-\kappa \delta}$ via both Maximum Likelihood Estimation (MLE) and log-linear OLS regression on empirical fill distances from mid-price.
- **Quoting Equations:**
  $$s_{\text{eff}} = s_{\text{mid}} + w_{\text{micro}}(p_{\text{micro}} - s_{\text{mid}}) + \beta_{\text{obi}} \cdot \text{OBI}_5 \cdot \text{spread}$$
  $$r(s_{\text{eff}}, q, t) = s_{\text{eff}} - q \gamma \sigma^2 (T - t), \qquad \delta^a + \delta^b = \gamma \sigma^2 (T - t) + \frac{2}{\gamma}\ln\!\left(1 + \frac{\gamma}{\kappa}\right)$$
  with exponentially decayed 5-level Order Book Imbalance ($\text{OBI}_5$), nearest-tick snapping, hard inventory limits (`±10 lots`), and passive touch-joining discipline.
- **Event-Driven Backtest:** Replays real LOBSTER L3 streams through the C++20 `OrderBook` with queue-position fill modeling, 5 ms order-entry latency, 100 ms quote-refresh cadence, and NASDAQ Tier-1 fee tiers (`-$0.0020/share` maker rebate, `+$0.0030/share` taker liquidation fee).

---

## Verified Results

### 1. LOBSTER Level 3 Replay Verification (2012-06-21, 10 Levels)

| Symbol | Messages Replayed | Snapshots Verified | TOB Price Match | TOB Exact (Price + Size) Match | Mismatches | Invariants |
| :--- | ---: | ---: | ---: | ---: | ---: | :---: |
| **AAPL** | 400,391 | 400,390 | **100.0000%** | **100.0000%** | **0** | PASS |
| **AMZN** | 269,748 | 269,747 | **100.0000%** | **100.0000%** | **0** | PASS |
| **MSFT** | 668,765 | 668,764 | **100.0000%** | **100.0000%** | **0** | PASS |
| **Total** | **1,338,904** | **1,338,901** | **100.0000%** | **100.0000%** | **0** | **PASS** |

### 2. C++20 Matching Engine Latency Micro-Benchmark (`-O3 -march=native`)

Measured on GitHub Actions `ubuntu-latest` x86-64 (GCC C++20 `-O3 -march=native`, calibrated TSC = 2.5961 GHz, RDTSCP overhead = 20.0 ns / 52 cycles):

| Workload | Messages | Median (p50) | p90 | p99 | p99.9 | Mean (`rdtsc`) | Mean (`steady_clock`) | Throughput |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **LOBSTER L3 Replay (AAPL)** | 400,390 | **20.0 ns** | 30.0 ns | 140.2 ns | 240.4 ns | 22.3 ns | 28.4 ns | **35.26 M msgs/sec** |
| **Synthetic Mixed (Limit/Mkt/Cancel/Mod)** | 1,000,000 | **30.0 ns** | 140.2 ns | 280.4 ns | 420.6 ns | 54.6 ns | 45.9 ns | **21.77 M msgs/sec** |

![C++20 Matching Engine Latency Benchmark](results/latency_benchmark.png)

### 3. Parameter Calibration ($\hat{\sigma}$ and $\lambda(\delta) = A e^{-\kappa \delta}$)

| Symbol | Executions | $\hat{\sigma}$ (`$/√s`) | Mean Market Spread | OLS $(\hat{A}, \hat{\kappa})$ | OLS $R^2$ | Poisson MLE $(\hat{A}, \hat{\kappa})$ |
| :--- | ---: | ---: | ---: | :---: | ---: | :---: |
| **AAPL** | 23,658 | `$0.0353` | `$0.1535` | `(1.98, 32.76)` | **0.963** | `(1.43, 25.57)` |
| **AMZN** | 8,974 | `$0.0199` | `$0.1309` | `(0.73, 31.48)` | **0.956** | `(0.52, 24.33)` |
| **MSFT** | 29,798 | `$0.0026` | `$0.0123` | `(37.51, 683.65)` | **1.000** | `(42.67, 702.39)` |

<p align="center">
  <img src="results/AAPL_calibration.png" width="48%" alt="AAPL Arrival Intensity Calibration" />
  <img src="results/MSFT_calibration.png" width="48%" alt="MSFT Arrival Intensity Calibration" />
</p>

### 4. Event-Driven Market-Making Backtest Comparison (Full Day & 26 × 15-Min Episodes)

Tested on real June 21, 2012 NASDAQ L3 feeds (a broad intraday sell-off session) with 100-share lots, `±10 lot` hard inventory cap, queue-priority fills, and NASDAQ Tier-1 fees (`-$0.0020/sh` maker rebate, `+$0.0030/sh` taker fee):

| Symbol | Strategy | Full-Day Net PnL | Intraday Inv Std | Intraday Inv Std Reduction | 15m Ep Mean PnL | 15m Terminal Inv Std | Terminal Inv Std Reduction | Fills |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **AAPL** | Symmetric Fixed-Spread | `$3,374.61`* | 7.12 lots | — | `-$80.41` | 8.23 lots | — | 2,097 |
| **AAPL** | Avellaneda–Stoikov | `$77.56` | 0.73 lots | **-89.7%** | **`-$19.34`** | **4.22 lots** | **-48.7%** | 2,218 |
| **AAPL** | Avellaneda–Stoikov + OBI | `-$69.70` | 0.82 lots | **-88.4%** | `-$29.78` | 4.60 lots | **-44.1%** | 2,196 |
| **AMZN** | Symmetric Fixed-Spread | `$268.96`* | 6.76 lots | — | `-$86.70` | 6.80 lots | — | 745 |
| **AMZN** | Avellaneda–Stoikov | `-$776.37` | 0.71 lots | **-89.5%** | **`-$49.53`** | 2.71 lots | **-60.1%** | 764 |
| **AMZN** | Avellaneda–Stoikov + OBI | `-$729.97` | 0.80 lots | **-88.2%** | `-$58.95` | **2.69 lots** | **-60.4%** | 646 |
| **MSFT** | Symmetric Fixed-Spread | `-$942.11` | 5.58 lots | — | `-$38.79` | 5.64 lots | — | 3,514 |
| **MSFT** | Avellaneda–Stoikov | `-$454.77` | 1.00 lots | **-82.1%** | `-$26.38` | **5.23 lots** | **-7.3%** | 2,154 |
| **MSFT** | Avellaneda–Stoikov + OBI | **`-$371.84`** | **0.87 lots** | **-84.4%** | **`-$24.23`** | 5.26 lots | **-6.7%** | 1,834 |

*\*Note on single-day directional drift:* On June 21, 2012, NASDAQ experienced a sharp intraday sell-off; the uncontrolled Symmetric Fixed-Spread baseline repeatedly saturated its `±10 lot` hard cap (`Inv Std = 5.6–7.1 lots`), generating erratic directional bets (a lucky short windfall on full-day AAPL despite averaging **`-$80.41/episode`** across the 26 independent 15-minute windows, and losing **`-$942.11`** on MSFT). Across all three symbols, Avellaneda–Stoikov inventory control cut intraday inventory variance by **84%–90%** and improved mean 15-minute episode PnL on every symbol (`+$61.07` on AAPL, `+$37.18` on AMZN, `+$14.56` on MSFT), while adding micro-price + 5-level OBI skew further reduced adverse-selection fills and improved full-day net PnL over pure A-S on both **MSFT (+`$82.93`)** and **AMZN (+`$46.40`)**.

![AAPL Backtest Dashboard](results/AAPL_backtest_dashboard.png)
![MSFT Backtest Dashboard](results/MSFT_backtest_dashboard.png)
![AAPL 15-Minute Episode Comparison](results/AAPL_episode_comparison.png)

---

## Build & Reproduce Locally

```bash
# 1. Configure & build Release binaries (-O3 -march=native)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# 2. Run all 16 GoogleTest unit & invariant stress tests
ctest --test-dir build --output-on-failure

# 3. Download official LOBSTER Level 3 sample CSVs (AAPL, AMZN, MSFT)
python3 scripts/download_lobster.py --symbols AAPL AMZN MSFT --out-dir data

# 4. Verify 100% LOBSTER Level 3 Top-of-Book replay accuracy
./build/lob_replay \
  data/AAPL_2012-06-21_34200000_57600000_message_10.csv \
  data/AAPL_2012-06-21_34200000_57600000_orderbook_10.csv 10

# 5. Run calibrated RDTSCP + steady_clock latency micro-benchmark
./build/lob_bench \
  --synth-msgs 1000000 \
  --lobster-msg data/AAPL_2012-06-21_34200000_57600000_message_10.csv \
  --lobster-book data/AAPL_2012-06-21_34200000_57600000_orderbook_10.csv \
  --symbol AAPL --levels 10 --out-json results/latency_benchmark.json

# 6. Run event-driven market-making backtests & generate calibration/dashboard plots
for SYM in AAPL AMZN MSFT; do
  ./build/lob_backtest \
    --msg data/${SYM}_2012-06-21_34200000_57600000_message_10.csv \
    --book data/${SYM}_2012-06-21_34200000_57600000_orderbook_10.csv \
    --symbol ${SYM} --levels 10 --out-dir results
done
python3 scripts/analyze_backtest.py --symbols AAPL AMZN MSFT --data-dir data --results-dir results
```

---

## Repository Structure

```text
├── .github/workflows/ci.yml        # Automated C++20 build, GoogleTest, LOBSTER replay, bench & plots
├── CMakeLists.txt                  # C++20 CMake build (-O3 -march=native) + GoogleTest FetchContent
├── include/lob/
│   ├── types.hpp                   # 64-byte cache-aligned Order struct (integer ticks), Trade, Snapshots
│   ├── slab_allocator.hpp          # Pre-allocated contiguous slab allocator + intrusive free-list
│   ├── flat_order_map.hpp          # Open-addressing flat hash map (SplitMix64, backward-shift erase)
│   ├── order_book.hpp              # O(1) flat tick ladder + 2-level bitset + intrusive FIFO matching engine
│   ├── lobster_parser.hpp          # Fast LOBSTER L3 CSV parser & snapshot-verified replayer
│   └── market_maker.hpp            # Avellaneda-Stoikov + micro-price/OBI quoter & event-driven backtester
├── src/
│   ├── order_book.cpp
│   ├── lobster_parser.cpp
│   ├── market_maker.cpp
│   ├── replay_main.cpp             # CLI: LOBSTER L3 replay & reference TOB verifier
│   ├── bench_main.cpp              # CLI: Calibrated RDTSCP & steady_clock latency micro-benchmark
│   └── backtest_main.cpp           # CLI: Multi-strategy full-day & multi-episode backtester
├── tests/
│   ├── test_order_book.cpp         # Matching, sweeps, FIFO, modify priority, slab/map fuzz, 50k invariants
│   ├── test_lobster_parser.cpp     # Timestamp/sentinel parsing & multi-event replay verification
│   └── test_market_maker.cpp       # Analytical A-S formulas, OBI skew, inventory limits
├── scripts/
│   ├── download_lobster.py         # Downloads official free LOBSTER L3 CSV samples
│   └── analyze_backtest.py         # Scipy MLE/OLS calibration verification & matplotlib dashboards
└── results/                        # Verified CI benchmark JSONs, backtest summaries & plots
```
