#!/usr/bin/env python3
"""Convert cTrader backtesting tick cache (.zticks) to the exporter CSV format.

The cTrader BacktestingCache stores real ticks as gzip-compressed binary:
    BacktestingCache/V1/<account>/<SYMBOL>/t1/YYYYMMDD.zticks

Each file is a single gzip stream of fixed 24-byte little-endian records:
    int64  timestamp_ms   (UTC, epoch milliseconds)
    int64  bid_scaled     (price * 1000)
    int64  ask_scaled     (price * 1000)

Rows with bid<=0 or ask<=0 (empty-book snapshots) are skipped. Output matches
tools/train_linear_alpha.py and tools/align_streams.py:
    receive_ns,symbol,bid,ask

This makes the cTrader cache a first-class training source WITHOUT depending
on cTrader having run an optimisation first — the ticks are already on disk
once cTrader has cached history for the symbol.

Usage:
    python tools/zticks_export.py "C:/.../BacktestingCache/V1/demo_xxx" XAUUSD \
        --out ticks/XAUUSD_cTrader-ICMarkets.csv [--price-scale 1000]
        [--from 20260101 --to 20260131]

.orig files (sidecars cTrader writes) are ignored; duplicate records across
them are not merged, only the .zticks day files are read.
stdlib only.
"""
import argparse
import datetime as dt
import glob
import gzip
import os
import struct
import sys


REC = 24
FMT = "<qqq"


def convert_day(path, symbol, price_scale, out):
    raw = gzip.open(path, "rb").read()
    if len(raw) % REC != 0:
        print(f"  warn: {os.path.basename(path)} size {len(raw)}%{REC}!=0; "
              f"truncating trailing bytes", file=sys.stderr)
    n = len(raw) // REC
    written = 0
    skipped = 0
    prev = 0
    for i in range(n):
        ts, bid, ask = struct.unpack_from(FMT, raw, i * REC)
        if bid <= 0 or ask <= 0 or ask < bid:
            skipped += 1
            continue
        if ts < prev:
            # cTrader day files should be monotonic; a dip means a reset.
            skipped += 1
            continue
        prev = ts
        ns = ts * 1_000_000
        out.write(f"{ns},{symbol},{bid/price_scale:.5f},{ask/price_scale:.5f}\n")
        written += 1
    return written, skipped


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cache_dir",
                    help=".../BacktestingCache/V1/<account> (contains SYMBOL/t1)")
    ap.add_argument("symbol", help="symbol folder, e.g. XAUUSD")
    ap.add_argument("--out", required=True)
    ap.add_argument("--price-scale", type=float, default=0,
                    help="divisor for stored integer prices; 0 = auto-infer "
                         "from magnitude (cTrader uses 1e5: XAUUSD 4527.45000, "
                         "EURUSD 1.17725)")
    ap.add_argument("--from", dest="dfrom", default=None, help="YYYYMMDD")
    ap.add_argument("--to", dest="dto", default=None, help="YYYYMMDD")
    a = ap.parse_args()

    day_dir = os.path.join(a.cache_dir, a.symbol, "t1")
    files = sorted(glob.glob(os.path.join(day_dir, "*.zticks")))
    if not files:
        raise SystemExit(f"no .zticks under {day_dir}")
    if a.dfrom:
        files = [f for f in files if os.path.basename(f)[:8] >= a.dfrom]
    if a.dto:
        files = [f for f in files if os.path.basename(f)[:8] <= a.dto]
    if not files:
        raise SystemExit("no files in the requested date range")

    total = 0
    skipped = 0
    first_ns = last_ns = None

    # Infer the price scale from a first valid tick when not given. cTrader
    # stores price * 1e5 (XAUUSD 4527.45000 -> 452745000; EURUSD 1.17725 ->
    # 117725). A wrong scale silently corrupts every price and every gap.
    scale = a.price_scale
    if scale <= 0:
        probe = None
        for f in files:
            raw = gzip.open(f, "rb").read()
            n = len(raw) // REC
            for i in range(n):
                ts, bid, ask = struct.unpack_from(FMT, raw, i * REC)
                if bid > 0 and ask > 0:
                    probe = bid
                    break
            if probe:
                break
        if not probe:
            raise SystemExit("cannot infer price scale (no valid tick)")
        # Prices realistically span 0.1 .. 1e6. Pick the power-of-ten scale that
        # lands the probe in that range with 5 decimals (cTrader convention).
        scale = 1e5
        v = probe / scale
        if not (0.01 <= v <= 1e6):
            # fall back: choose scale so result is in [0.1, 1e5]
            import math
            digits = int(math.floor(math.log10(probe))) - 1
            scale = 10.0 ** max(0, digits)
        print(f"auto price scale = {scale:g} (probe {probe} -> {probe/scale:.5f})")

    with open(a.out, "w") as out:
        out.write("receive_ns,symbol,bid,ask\n")
        for f in files:
            w, s = convert_day(f, a.symbol, scale, out)
            total += w
            skipped += s
            if w:
                if first_ns is None:
                    first_ns = None  # set below from first line
            day = os.path.basename(f)[:8]
            print(f"  {day}: {w} rows ({s} skipped)")

    if total == 0:
        raise SystemExit("no usable ticks (all filtered)")
    # Report span from the file we just wrote (cheap, first/last data line).
    with open(a.out, "rb") as f:
        f.readline()
        first = f.readline().decode().split(",")[0]
        f.seek(0, os.SEEK_END)
        # read last ~200 bytes
        back = min(200, f.tell())
        f.seek(-back, os.SEEK_END)
        last = f.read().decode(errors="ignore").strip().splitlines()[-1].split(",")[0]
    t0 = dt.datetime.fromtimestamp(int(first) / 1e9, dt.timezone.utc)
    t1 = dt.datetime.fromtimestamp(int(last) / 1e9, dt.timezone.utc)
    print(f"wrote {total} rows to {a.out} ({skipped} skipped) "
          f"{t0:%Y-%m-%d %H:%M} .. {t1:%Y-%m-%d %H:%M} UTC")


if __name__ == "__main__":
    main()
