#!/usr/bin/env python3
"""Download official free LOBSTER Level 3 sample CSV files (AAPL, AMZN, MSFT, 2012-06-21, 10 levels)."""

from __future__ import annotations

import argparse
import pathlib
import urllib.request

HF_BASE = (
    "https://huggingface.co/datasets/totalorganfailure/lobster-data/resolve/main"
)

SYMBOLS = ("AAPL", "AMZN", "MSFT", "GOOG", "INTC")


def download_file(url: str, target: pathlib.Path) -> None:
    if target.exists() and target.stat().st_size > 0:
        print(f"  [skip] {target.name} already exists ({target.stat().st_size:,} bytes)")
        return
    print(f"  Downloading {url} ...")
    req = urllib.request.Request(
        url,
        headers={"User-Agent": "Mozilla/5.0 (LOBSTER-Sample-Downloader)"},
    )
    with urllib.request.urlopen(req, timeout=120) as resp:
        data = resp.read()
    target.write_bytes(data)
    line_count = data.count(b"\n")
    print(f"  Saved {target.name} ({len(data):,} bytes, {line_count:,} rows)")


def download_symbol(symbol: str, out_dir: pathlib.Path, levels: int = 10) -> None:
    folder = f"LOBSTER_SampleFile_{symbol}_2012-06-21_{levels}"
    msg_name = f"{symbol}_2012-06-21_34200000_57600000_message_{levels}.csv"
    book_name = f"{symbol}_2012-06-21_34200000_57600000_orderbook_{levels}.csv"

    print(f"[{symbol}] Fetching Level {levels} LOBSTER 2012-06-21 sample ...")
    download_file(f"{HF_BASE}/{folder}/{msg_name}", out_dir / msg_name)
    download_file(f"{HF_BASE}/{folder}/{book_name}", out_dir / book_name)


def main() -> None:
    parser = argparse.ArgumentParser(description="Download free LOBSTER L3 sample CSV files")
    parser.add_argument("--symbols", nargs="+", default=["AAPL", "AMZN", "MSFT"], choices=SYMBOLS)
    parser.add_argument("--levels", type=int, default=10, choices=(1, 5, 10))
    parser.add_argument("--out-dir", type=pathlib.Path, default=pathlib.Path("data"))
    args = parser.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    for sym in args.symbols:
        download_symbol(sym, args.out_dir, args.levels)


if __name__ == "__main__":
    main()
