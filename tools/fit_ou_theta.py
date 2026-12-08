#!/usr/bin/env python3
"""Fit an Ornstein-Uhlenbeck theta (mean-reversion speed) for a symbol's gap.

The engine's gap-convergence exit (A4) can derive its start delay from one OU
half-life instead of a hand-tuned `close_gap_start_delay_ms`. This tool estimates
theta from a tick CSV so the delay can be data-driven, per symbol.

Usage:
    python fit_ou_theta.py ticks.csv --symbol EURUSD --point 1e-5

CSV columns: receive_ns,symbol,bid,ask (TickWriter export format).

Model: treat the deviation of mid from a rolling mean (in points) as an OU
process. Fit AR(1) x[t] = a + b*x[t-1] at the median inter-tick spacing dt_ms;
for an OU process b = exp(-theta*dt), so theta = -ln(b)/dt  (1/ms). The half-life
ln(2)/theta is printed as the suggested `close_gap_start_delay_ms`.

Output: prints `ou_theta=<value>` (set as `<SYM>.ou_theta` in the config). Values
are per symbol — each has its own point_px and gap dynamics; never global.

Caveat: the fitted variable is the deviation from the rolling mean (window W),
which is exactly what close_gap acts on. Removing a rolling mean detrends the
series, so for a very slow process (half-life >> window spacing) the estimate is
biased fast. Use a window large relative to the intended horizon, and treat the
output as a starting point to validate against realised gap convergence.

stdlib only.
"""
import argparse
import csv
import math

LN2 = 0.6931471805599453


def load_series(path, symbol):
    mids, ts = [], []
    with open(path, newline="") as f:
        reader = csv.reader(f)
        header = next(reader, None)
        if not header or header[0] != "receive_ns":
            raise SystemExit("CSV must start with: receive_ns,symbol,bid,ask,...")
        for row in reader:
            try:
                if symbol and row[1] != symbol:
                    continue
                ts.append(int(row[0]))
                mids.append((float(row[2]) + float(row[3])) / 2.0)
            except (ValueError, IndexError):
                continue
    return ts, mids


def rolling_dev(mids, window):
    devs = []
    for i in range(window, len(mids)):
        w = mids[i - window:i]
        mean = sum(w) / len(w)
        devs.append(mids[i] - mean)
    return devs


def median_dt_ms(ts):
    if len(ts) < 2:
        return 0.0
    diffs = sorted(ts[i] - ts[i - 1] for i in range(1, len(ts)))
    mid = diffs[len(diffs) // 2]
    return mid / 1e6  # ns -> ms


def ar1_theta(devs, dt_ms):
    n = len(devs)
    if n < 3 or dt_ms <= 0.0:
        return 0.0, 0.0
    sx = sy = sxx = sxy = 0.0
    m = n - 1
    for i in range(1, n):
        px, cy = devs[i - 1], devs[i]
        sx += px
        sy += cy
        sxx += px * px
        sxy += px * cy
    denom = m * sxx - sx * sx
    if abs(denom) < 1e-18:
        return 0.0, 0.0
    b = (m * sxy - sx * sy) / denom
    if not (0.0 < b < 1.0):
        return 0.0, b  # not mean-reverting
    theta = -math.log(b) / dt_ms
    return (theta if theta > 0.0 else 0.0), b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", help="tick CSV: receive_ns,symbol,bid,ask,...")
    ap.add_argument("--symbol", default=None, help="filter by symbol")
    ap.add_argument("--point", type=float, default=1e-5, help="point size")
    ap.add_argument("--window", type=int, default=32,
                    help="rolling window for the mean the gap deviates from")
    a = ap.parse_args()

    ts, mids = load_series(a.csv, a.symbol)
    if len(mids) < a.window + 10:
        raise SystemExit(f"need more samples (got {len(mids)})")
    devs_pts = [d / a.point for d in rolling_dev(mids, a.window)]
    dt_ms = median_dt_ms(ts[a.window:])
    theta, b = ar1_theta(devs_pts, dt_ms)
    if theta <= 0.0:
        print(f"ou_theta=0  (no mean reversion; AR1 b={b:.4f}, dt={dt_ms:.3f}ms)")
        return
    half_life = LN2 / theta
    print(f"ou_theta={theta:.8g}  (AR1 b={b:.4f}, dt={dt_ms:.3f}ms, "
          f"half_life={half_life:.1f}ms)")
    print(f"suggested {a.symbol or 'SYM'}.ou_theta={theta:.8g}  "
          f"-> close_gap_start_delay_ms ~= {half_life:.0f}")


if __name__ == "__main__":
    main()
