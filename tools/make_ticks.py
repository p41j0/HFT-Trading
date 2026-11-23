#!/usr/bin/env python3
"""Synthetic TFW1 tick generator for the hft_backtest pipeline (roadmap #24).

Creates a TickWriter-compatible binary archive ("TFW1" header + 64-byte
records) with two simulated venues: venue 1 walks freely, venue 2 mirrors
venue 1's price with a configurable lag plus a little independent noise.
The lag creates the cross-venue gaps that the momentum backtester trades.

Usage:
  python make_ticks.py --out ticks/synth_xau.tfx --symbol XAUUSDs \
      --start 3500.00 --point 0.01 --spread-points 12 --minutes 5
"""
import argparse
import math
import random
import struct

REC = struct.Struct("<QQI12sqqdd")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--symbol", default="XAUUSDs")
    ap.add_argument("--start", type=float, default=3500.0)
    ap.add_argument("--point", type=float, default=0.01)
    ap.add_argument("--spread-points", type=int, default=12)
    ap.add_argument("--minutes", type=float, default=10.0)
    ap.add_argument("--rate", type=float, default=5.0, help="ticks/sec/venue")
    ap.add_argument("--vol-per-sqrt-sec", type=float, default=0.35,
                    help="price stddev per sqrt(second) in quote ccy")
    ap.add_argument("--lag-sec", type=float, default=0.5)
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--venue-a", type=int, default=1)
    ap.add_argument("--venue-b", type=int, default=2)
    a = ap.parse_args()

    rng = random.Random(a.seed)
    scale = 1e8  # Px unit
    sp = max(1, a.spread_points) / 100.0  # points of 0.01 -> price
    dt = 1.0 / a.rate
    total = int(a.minutes * 60 * a.rate)
    t0 = 1_771_000_000_000_000_000  # arbitrary ns base

    sym = a.symbol.encode("ascii")[:11].ljust(12, b"\x00")
    # leader history sampled at tick granularity, indexed by tick number
    hist = []
    mid = a.start
    with open(a.out, "wb") as f:
        f.write(b"TFW1")
        f.write(struct.pack("<I", 1))
        f.write(struct.pack("<Q", t0))
        for i in range(total):
            # random walk for the leader; slow venue reads back lag_sec ago
            shock = rng.gauss(0.0, a.vol_per_sqrt_sec * math.sqrt(dt))
            mid += shock
            hist.append(mid)
            lag_ticks = max(1, int(a.lag_sec * a.rate))
            slow = hist[max(0, i - lag_ticks)]
            slow += rng.gauss(0.0, a.vol_per_sqrt_sec * math.sqrt(dt) * 0.3)
            ns = t0 + int(i * dt * 1e9)
            for venue, px in ((a.venue_a, mid), (a.venue_b, slow)):
                bid = int(round((px - sp / 2.0) * scale))
                ask = int(round((px + sp / 2.0) * scale))
                f.write(REC.pack(ns, ns, venue, sym, bid, ask,
                                 1.0, 1.0))
    print("wrote", a.out, "records", total * 2)


if __name__ == "__main__":
    main()