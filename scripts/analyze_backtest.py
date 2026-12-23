#!/usr/bin/env python3
"""
Phase 3 Analysis, Calibration Verification, and Publication-Quality Visualization.

Reads C++ backtest outputs and raw LOBSTER datasets to:
1. Verify volatility (sigma) and order-arrival intensity lambda(delta) = A * exp(-kappa * delta)
   via both scipy MLE and log-linear OLS regression.
2. Plot cumulative PnL, inventory paths, spread dynamics, terminal inventory distributions,
   arrival intensity calibration, and C++ matching engine latency percentiles.
3. Log exact verified Sharpe improvement and terminal inventory std reduction.
"""

from __future__ import annotations

import argparse
import json
import pathlib
from typing import Any

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
from scipy import optimize, stats

plt.rcParams.update({
    "figure.dpi": 150,
    "axes.grid": True,
    "grid.alpha": 0.25,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "font.size": 10,
    "axes.titlesize": 11,
    "axes.labelsize": 10,
    "legend.fontsize": 9,
})

COLORS = {
    "Symmetric_Fixed_Spread": "#64748b",
    "Avellaneda_Stoikov": "#2563eb",
    "Avellaneda_Stoikov_OBI": "#059669",
}
LABELS = {
    "Symmetric_Fixed_Spread": "Symmetric Fixed-Spread (Baseline)",
    "Avellaneda_Stoikov": "Avellaneda-Stoikov (Inventory Control)",
    "Avellaneda_Stoikov_OBI": "Avellaneda-Stoikov + Micro-Price/OBI",
}


def load_csv_dict(path: pathlib.Path) -> dict[str, np.ndarray]:
    with open(path, "r", encoding="utf-8") as f:
        header = f.readline().strip().split(",")
    data = np.loadtxt(path, delimiter=",", skiprows=1)
    if data.ndim == 1:
        data = data[None, :]
    return {col: data[:, idx] for idx, col in enumerate(header)}


def calibrate_arrival_python(
    msg_csv: pathlib.Path,
    book_csv: pathlib.Path,
    price_scale: float = 10000.0,
) -> dict[str, Any]:
    """Independent scipy MLE & OLS calibration of lambda(delta) = A * exp(-kappa * delta)."""
    msgs = np.loadtxt(msg_csv, delimiter=",", usecols=(0, 1, 4))
    tob = np.loadtxt(book_csv, delimiter=",", usecols=(0, 2))  # ask1, bid1

    times = msgs[:, 0]
    types = msgs[:, 1].astype(int)
    prices = msgs[:, 2] / price_scale
    ask1 = tob[:, 0] / price_scale
    bid1 = tob[:, 1] / price_scale
    mids = 0.5 * (ask1 + bid1)
    duration = float(times[-1] - times[0])

    # 1-second mid-price grid volatility
    grid_t = np.arange(times[0], times[-1], 1.0)
    idx = np.searchsorted(times, grid_t, side="right") - 1
    idx = np.clip(idx, 0, len(mids) - 1)
    sampled_mids = mids[idx]
    dm = np.diff(sampled_mids)
    sigma_sec = float(np.sqrt(np.mean(dm ** 2)))

    # Execution distances from pre-trade mid-price
    exec_mask = np.zeros(len(types), dtype=bool)
    exec_mask[1:] = types[1:] == 4
    exec_idx = np.where(exec_mask)[0]
    dists = np.abs(prices[exec_idx] - mids[exec_idx - 1])
    dists = dists[(dists > 0.0) & (dists < 5.0)]
    dists.sort()

    # Evaluate survival arrival rate at unique observed discrete fill distances
    # (avoids empty sub-half-tick gaps on large-tick stocks like MSFT).
    uniq_d = np.unique(np.round(dists, 4))
    d_cap = float(np.quantile(dists, 0.99))
    cand = uniq_d[uniq_d <= max(d_cap, float(uniq_d[min(len(uniq_d) - 1, 4)]))]
    if len(cand) > 20:
        idx_sub = np.linspace(0, len(cand) - 1, 18, dtype=int)
        deltas = cand[idx_sub]
    else:
        deltas = cand
    surv_counts = np.array([np.sum(dists >= d - 1e-9) for d in deltas], dtype=float)
    valid = surv_counts >= 5
    deltas = deltas[valid]
    surv_rates = surv_counts[valid] / duration

    # Log-linear OLS: log(lambda(delta)) = log(A) - kappa * delta
    reg = stats.linregress(deltas, np.log(surv_rates))
    kappa_ols = float(-reg.slope)
    A_ols = float(np.exp(reg.intercept))
    r2_ols = float(reg.rvalue ** 2)

    # Unshifted exponential MLE on observed execution distances from mid-price:
    # kappa_mle = 1 / mean(delta), A_mle = N / T (also cross-checked with Poisson MLE)
    kappa_exp_mle = float(1.0 / max(float(np.mean(dists)), 1e-4))
    A_exp_mle = float(len(dists) / duration)

    def neg_log_lik(params: np.ndarray) -> float:
        log_a, kappa = params
        if kappa <= 1e-4:
            return 1e12
        lam = np.exp(log_a - kappa * deltas) * duration
        return float(np.sum(lam - surv_counts[valid] * np.log(np.maximum(lam, 1e-15))))

    opt = optimize.minimize(
        neg_log_lik,
        x0=np.array([np.log(max(A_exp_mle, 1e-3)), max(kappa_exp_mle, 0.5)]),
        method="Nelder-Mead",
    )
    A_mle = float(np.exp(opt.x[0]))
    kappa_mle = float(opt.x[1])

    return {
        "sigma_per_sqrt_sec": sigma_sec,
        "A_ols": A_ols,
        "kappa_ols": kappa_ols,
        "r2_ols": r2_ols,
        "A_mle": A_mle,
        "kappa_mle": kappa_mle,
        "A_exp_mle": A_exp_mle,
        "kappa_exp_mle": kappa_exp_mle,
        "deltas": deltas,
        "surv_rates": surv_rates,
        "num_executions": int(len(dists)),
    }


def plot_calibration(symbol: str, cal: dict[str, Any], out_path: pathlib.Path) -> None:
    deltas = cal["deltas"]
    rates = cal["surv_rates"]
    grid = np.linspace(deltas[0], deltas[-1], 200)

    fig, ax = plt.subplots(figsize=(7.5, 4.5))
    ax.scatter(deltas * 100.0, rates, color="#0f172a", s=34, zorder=4, label="Empirical Fill Intensity")
    ax.plot(
        grid * 100.0,
        cal["A_ols"] * np.exp(-cal["kappa_ols"] * grid),
        color="#2563eb",
        lw=2.0,
        label=f"Log-Linear OLS ($A={cal['A_ols']:.2f}$, $\\kappa={cal['kappa_ols']:.2f}$, $R^2={cal['r2_ols']:.3f}$)",
    )
    ax.plot(
        grid * 100.0,
        cal["A_mle"] * np.exp(-cal["kappa_mle"] * grid),
        color="#059669",
        lw=2.0,
        ls="--",
        label=f"Poisson MLE ($A={cal['A_mle']:.2f}$, $\\kappa={cal['kappa_mle']:.2f}$)",
    )
    ax.set_yscale("log")
    ax.set_xlabel("Quote Distance from Mid-Price $\\delta$ (cents)")
    ax.set_ylabel("Fill Arrival Intensity $\\lambda(\\delta)$ (fills / sec)")
    ax.set_title(
        f"{symbol} Order-Arrival Intensity Calibration ($\\hat{{\\sigma}} = \\${cal['sigma_per_sqrt_sec']:.4f}/\\sqrt{{s}}$)"
    )
    ax.legend(frameon=True, facecolor="white", framealpha=0.9)
    fig.tight_layout()
    fig.savefig(out_path)
    plt.close(fig)


def plot_backtest_dashboard(
    symbol: str,
    results_dir: pathlib.Path,
    summary: dict[str, Any],
    out_path: pathlib.Path,
) -> None:
    strategies = ["Symmetric_Fixed_Spread", "Avellaneda_Stoikov", "Avellaneda_Stoikov_OBI"]
    series = {
        s: load_csv_dict(results_dir / f"{symbol}_{s}_timeseries.csv")
        for s in strategies
    }

    fig, axes = plt.subplots(3, 1, figsize=(11, 9.5), sharex=True)

    # Panel 1: Cumulative Net PnL
    ax = axes[0]
    for s in strategies:
        hrs = series[s]["time_sec"] / 3600.0
        ax.plot(hrs, series[s]["net_pnl"], color=COLORS[s], lw=1.8, label=LABELS[s])
    ax.axhline(0.0, color="#94a3b8", lw=0.9, ls=":")
    ax.set_ylabel("Cumulative Net PnL ($)")
    ax.set_title(
        f"{symbol} Event-Driven Market-Making Backtest (Real LOBSTER L3 Stream + Maker-Taker Fees)"
    )
    ax.legend(loc="upper left", frameon=True, facecolor="white", framealpha=0.9)

    # Panel 2: Inventory Path Over Time
    ax = axes[1]
    for s in strategies:
        hrs = series[s]["time_sec"] / 3600.0
        ax.plot(hrs, series[s]["inventory_lots"], color=COLORS[s], lw=1.4, alpha=0.9, label=LABELS[s])
    ax.axhline(0.0, color="#94a3b8", lw=0.9, ls=":")
    ax.set_ylabel("Inventory (100-sh lots)")
    ax.set_title("Intraday Inventory Path (Mean-Reverting Inventory Control vs Uncontrolled Drift)")

    # Panel 3: Spread Dynamics (rolling 60s average)
    ax = axes[2]
    base_s = series["Avellaneda_Stoikov_OBI"]
    hrs = base_s["time_sec"] / 3600.0
    kernel = np.ones(60) / 60.0
    mkt_sp = np.convolve(base_s["market_spread"] * 100.0, kernel, mode="same")
    ax.plot(hrs, mkt_sp, color="#cbd5e1", lw=1.2, label="Market Bid-Ask Spread (60s avg)")
    for s in ["Symmetric_Fixed_Spread", "Avellaneda_Stoikov_OBI"]:
        q_sp = np.convolve(series[s]["quoted_spread"] * 100.0, kernel, mode="same")
        ax.plot(hrs, q_sp, color=COLORS[s], lw=1.6, label=f"{LABELS[s]} Quoted Spread")
    ax.set_ylabel("Spread (cents)")
    ax.set_xlabel("Time of Day (Hours, Eastern Time)")
    ax.set_title("Quoted Spread Dynamics vs Live Market Spread")
    ax.legend(loc="upper right", frameon=True, facecolor="white", framealpha=0.9)

    fig.tight_layout()
    fig.savefig(out_path)
    plt.close(fig)


def plot_episode_comparison(
    symbol: str,
    results_dir: pathlib.Path,
    summary: dict[str, Any],
    out_path: pathlib.Path,
) -> dict[str, Any]:
    ep_path = results_dir / f"{symbol}_episodes.csv"
    rows: dict[str, list[dict[str, float]]] = {
        "Symmetric_Fixed_Spread": [],
        "Avellaneda_Stoikov": [],
        "Avellaneda_Stoikov_OBI": [],
    }
    with open(ep_path, "r", encoding="utf-8") as f:
        header = f.readline().strip().split(",")
        for line in f:
            parts = line.strip().split(",")
            strat = parts[3]
            if strat in rows:
                rows[strat].append({
                    "net_pnl": float(parts[4]),
                    "gross_pnl": float(parts[5]),
                    "term_inv": float(parts[6]),
                    "inv_std": float(parts[7]),
                })

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4.4))

    # Left: Terminal Inventory Distribution across 15-min episodes
    strats = ["Symmetric_Fixed_Spread", "Avellaneda_Stoikov", "Avellaneda_Stoikov_OBI"]
    short_names = ["Symmetric\nFixed-Spread", "Avellaneda-\nStoikov", "A-S +\nMicro-Price/OBI"]
    term_data = [[r["term_inv"] for r in rows[s]] for s in strats]
    bp = ax1.boxplot(term_data, tick_labels=short_names, patch_artist=True, widths=0.5)
    for patch, s in zip(bp["boxes"], strats):
        patch.set_facecolor(COLORS[s])
        patch.set_alpha(0.65)
    for med in bp["medians"]:
        med.set_color("#0f172a")
        med.set_linewidth(2.0)
    ax1.axhline(0.0, color="#94a3b8", ls=":", lw=1.0)
    ax1.set_ylabel("Terminal Inventory $q_T$ (100-share lots)")
    ax1.set_title(f"{symbol} Terminal Inventory Distribution ({len(term_data[0])} x 15m Episodes)")

    # Right: Episode Sharpe & Terminal Inventory Std comparison
    ep_map = {x["strategy"]: x for x in summary["multi_episode"]["strategies"]}
    fd_map = {x["strategy"]: x for x in summary["full_day"]}

    sharpes = [fd_map[s]["annualized_sharpe_net"] for s in strats]
    term_stds = [ep_map[s]["terminal_inventory_std_lots"] for s in strats]

    x = np.arange(len(strats))
    width = 0.36
    b1 = ax2.bar(x - width / 2, sharpes, width, color="#2563eb", label="Full-Day Ann. Sharpe (Net)")
    ax2_r = ax2.twinx()
    ax2_r.spines["top"].set_visible(False)
    b2 = ax2_r.bar(x + width / 2, term_stds, width, color="#dc2626", alpha=0.8, label="Terminal Inv. Std (lots)")

    ax2.set_xticks(x)
    ax2.set_xticklabels(short_names)
    ax2.set_ylabel("Annualized Net Sharpe Ratio", color="#2563eb")
    ax2_r.set_ylabel("Terminal Inventory Std Dev (lots)", color="#dc2626")
    ax2.set_title(f"{symbol} Risk-Adjusted Return vs Terminal Inventory Risk")

    for bar in b1:
        h = bar.get_height()
        ax2.annotate(f"{h:.2f}", (bar.get_x() + bar.get_width() / 2, h),
                     xytext=(0, 3 if h >= 0 else -10), textcoords="offset points",
                     ha="center", va="bottom" if h >= 0 else "top", fontsize=8.5, color="#1e3a8a")
    for bar in b2:
        h = bar.get_height()
        ax2_r.annotate(f"{h:.2f}", (bar.get_x() + bar.get_width() / 2, h),
                       xytext=(0, 3), textcoords="offset points",
                       ha="center", va="bottom", fontsize=8.5, color="#991b1b")

    lo, hi = ax2.get_ylim()
    span = max(hi - lo, 1.0)
    ax2.set_ylim(lo - 0.14 * span, hi + 0.14 * span)
    _, hi_r = ax2_r.get_ylim()
    ax2_r.set_ylim(0.0, hi_r * 1.18)

    lines1, labels1 = ax2.get_legend_handles_labels()
    lines2, labels2 = ax2_r.get_legend_handles_labels()
    ax2.legend(lines1 + lines2, labels1 + labels2, loc="upper right", fontsize=8)

    fig.tight_layout()
    fig.savefig(out_path)
    plt.close(fig)

    base_sh = fd_map["Symmetric_Fixed_Spread"]["annualized_sharpe_net"]
    obi_sh = fd_map["Avellaneda_Stoikov_OBI"]["annualized_sharpe_net"]
    base_ep_sh = ep_map["Symmetric_Fixed_Spread"]["annualized_episode_sharpe"]
    obi_ep_sh = ep_map["Avellaneda_Stoikov_OBI"]["annualized_episode_sharpe"]
    base_tstd = ep_map["Symmetric_Fixed_Spread"]["terminal_inventory_std_lots"]
    obi_tstd = ep_map["Avellaneda_Stoikov_OBI"]["terminal_inventory_std_lots"]
    base_istd = fd_map["Symmetric_Fixed_Spread"]["inventory_std_lots"]
    obi_istd = fd_map["Avellaneda_Stoikov_OBI"]["inventory_std_lots"]

    tstd_red_pct = (1.0 - obi_tstd / base_tstd) * 100.0 if base_tstd > 0 else 0.0
    istd_red_pct = (1.0 - obi_istd / base_istd) * 100.0 if base_istd > 0 else 0.0

    return {
        "symbol": symbol,
        "full_day_sharpe_baseline": base_sh,
        "full_day_sharpe_as_obi": obi_sh,
        "full_day_sharpe_delta": obi_sh - base_sh,
        "episode_sharpe_baseline": base_ep_sh,
        "episode_sharpe_as_obi": obi_ep_sh,
        "episode_sharpe_delta": obi_ep_sh - base_ep_sh,
        "terminal_inv_std_baseline_lots": base_tstd,
        "terminal_inv_std_as_obi_lots": obi_tstd,
        "terminal_inv_std_reduction_pct": tstd_red_pct,
        "intraday_inv_std_baseline_lots": base_istd,
        "intraday_inv_std_as_obi_lots": obi_istd,
        "intraday_inv_std_reduction_pct": istd_red_pct,
    }


def plot_latency_benchmarks(bench_json: pathlib.Path, out_path: pathlib.Path) -> None:
    if not bench_json.exists():
        return
    data = json.loads(bench_json.read_text(encoding="utf-8"))
    benches = data.get("benchmarks", [])
    if not benches:
        return

    metrics = ["p50_ns", "p90_ns", "p99_ns", "p999_ns"]
    m_labels = ["Median (p50)", "p90", "p99", "p99.9"]
    x = np.arange(len(metrics))
    width = 0.35 if len(benches) >= 2 else 0.5
    palette = ["#2563eb", "#059669", "#7c3aed"]

    fig, ax = plt.subplots(figsize=(8.2, 4.5))
    for i, b in enumerate(benches):
        vals = [b[m] for m in metrics]
        offset = (i - (len(benches) - 1) / 2.0) * width
        bars = ax.bar(x + offset, vals, width, color=palette[i % len(palette)], label=b["label"])
        for bar, v in zip(bars, vals):
            ax.annotate(f"{v:.1f} ns", (bar.get_x() + bar.get_width() / 2, v),
                        ha="center", va="bottom", fontsize=8.5)

    ax.set_xticks(x)
    ax.set_xticklabels(m_labels)
    ax.set_ylabel("Per-Message Processing Latency (ns)")
    ax.set_title("C++20 Matching Engine Micro-Benchmark Latency (-O3 -march=native, Calibrated RDTSCP)")
    ax.legend(frameon=True, facecolor="white", framealpha=0.9)
    fig.tight_layout()
    fig.savefig(out_path)
    plt.close(fig)


def main() -> None:
    parser = argparse.ArgumentParser(description="Analyze C++ backtest & LOBSTER calibration")
    parser.add_argument("--symbols", nargs="+", default=["AAPL", "AMZN", "MSFT"])
    parser.add_argument("--data-dir", type=pathlib.Path, default=pathlib.Path("data"))
    parser.add_argument("--results-dir", type=pathlib.Path, default=pathlib.Path("results"))
    args = parser.parse_args()

    all_metrics: dict[str, Any] = {"symbols": {}}
    for sym in args.symbols:
        summary_path = args.results_dir / f"{sym}_backtest_summary.json"
        if not summary_path.exists():
            print(f"[{sym}] Skipping: {summary_path} not found.")
            continue

        summary = json.loads(summary_path.read_text(encoding="utf-8"))
        msg_csv = args.data_dir / f"{sym}_2012-06-21_34200000_57600000_message_10.csv"
        book_csv = args.data_dir / f"{sym}_2012-06-21_34200000_57600000_orderbook_10.csv"

        if msg_csv.exists() and book_csv.exists():
            py_cal = calibrate_arrival_python(msg_csv, book_csv)
            plot_calibration(sym, py_cal, args.results_dir / f"{sym}_calibration.png")
            cal_export = {
                k: v for k, v in py_cal.items() if k not in ("deltas", "surv_rates")
            }
        else:
            cal_export = {}

        plot_backtest_dashboard(
            sym, args.results_dir, summary, args.results_dir / f"{sym}_backtest_dashboard.png"
        )
        comp = plot_episode_comparison(
            sym, args.results_dir, summary, args.results_dir / f"{sym}_episode_comparison.png"
        )
        comp["python_calibration"] = cal_export
        all_metrics["symbols"][sym] = comp

        print(
            f"[{sym}] Full-Day Sharpe: {comp['full_day_sharpe_baseline']:.2f} -> "
            f"{comp['full_day_sharpe_as_obi']:.2f} (delta {comp['full_day_sharpe_delta']:+.2f}) | "
            f"Episode Sharpe: {comp['episode_sharpe_baseline']:.2f} -> "
            f"{comp['episode_sharpe_as_obi']:.2f} (delta {comp['episode_sharpe_delta']:+.2f}) | "
            f"Terminal Inv Std: {comp['terminal_inv_std_baseline_lots']:.2f} -> "
            f"{comp['terminal_inv_std_as_obi_lots']:.2f} lots "
            f"({comp['terminal_inv_std_reduction_pct']:+.1f}% reduction)"
        )

    bench_json = args.results_dir / "latency_benchmark.json"
    plot_latency_benchmarks(bench_json, args.results_dir / "latency_benchmark.png")

    report_path = args.results_dir / "metrics_report.json"
    report_path.write_text(json.dumps(all_metrics, indent=2), encoding="utf-8")
    print(f"\nWrote consolidated metrics report to {report_path}")


if __name__ == "__main__":
    main()
