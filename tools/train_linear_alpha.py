#!/usr/bin/env python3
"""Train a linear ML-alpha model on tick CSV data -> flat JSON weights.

Usage:
    python train_linear_alpha.py ticks.csv --window 32 --out model.json

CSV columns expected: receive_ns,symbol,bid,ask (TickWriter export format).

Output model format (flat JSON consumed by MlModel::load_file):
    {"w0":..., ..., "mean":[...], "std":[...], "b":..., "threshold":...}

Features mirror MlAlphaStrategy::evaluate() EXACTLY (canonical 6-feature
hft::FeatureStore layout, M2):
    x0 = (mid - mean_window) / point        deviation
    x1 = (mid - mid[-1]) / point            1-tick momentum
    x2 = (mid - mid[-3]) / point            3-tick momentum
    x3 = (mid - mid[-7]) / point            7-tick momentum
    x4 = last tick direction (-1/0/+1)
    x5 = (ask - bid) / point                spread in points
Label: forward N-tick return in points (default 10).

M3: features are standardised (z = (x-mean)/std) and the weights are fitted
with Ridge (L2) regression. The SAME mean/std is written to the model so the
engine standardises identically at inference and online update.

stdlib only -- no numpy required.
"""
import argparse
import csv
import json
import math

# Must match MlModel::kMinStd: floor for a standard-deviation denominator.
KMIN_STD = 1e-3


def load_series(path, symbol):
    mids, spreads, ts_ns = [], [], []
    with open(path, newline="") as f:
        reader = csv.reader(f)
        header = next(reader, None)
        if not header or header[0] != "receive_ns":
            raise SystemExit("CSV must start with: receive_ns,symbol,bid,ask,...")
        for row in reader:
            try:
                if symbol and row[1] != symbol:
                    continue
                t = int(row[0])
                bid, ask = float(row[2]), float(row[3])
                if ask < bid or bid <= 0.0:
                    continue
                ts_ns.append(t)
                mids.append((bid + ask) / 2.0)
                spreads.append(ask - bid)
            except (ValueError, IndexError):
                continue
    if ts_ns:
        # Enforce one time base: receive_ns must be non-decreasing. MT5 exports
        # are normalised to UTC; a decrease means mixed clocks or a shuffled
        # file. Sort defensively and report, rather than train on garbage order.
        if any(ts_ns[i] < ts_ns[i - 1] for i in range(1, len(ts_ns))):
            order = sorted(range(len(ts_ns)), key=lambda i: ts_ns[i])
            ts_ns = [ts_ns[i] for i in order]
            mids = [mids[i] for i in order]
            spreads = [spreads[i] for i in order]
            print("note: receive_ns was not monotonic; sorted by time")
        # The model uses only tick ORDER and gaps, never absolute wall-clock, so
        # a residual server offset between files is harmless once both are
        # normalised (UTC). Report the span so a wrong range is visible.
        span_h = (ts_ns[-1] - ts_ns[0]) / 1e9 / 3600.0
        dts = sorted((ts_ns[i] - ts_ns[i - 1]) for i in range(1, len(ts_ns)))
        med_ms = (dts[len(dts) // 2] / 1e6) if dts else 0.0
        print(f"loaded {len(mids)} rows, span {span_h:.1f} h, "
              f"median dt {med_ms:.1f} ms")
    return mids, spreads


def build_rows(mids, spreads, point, window, horizon):
    xs, ys = [], []
    # The rolling mean needs `window` samples and the longest momentum lookback
    # is 7 ticks, so start at max(window, 8) to always have a non-empty window.
    start = max(window, 8)
    for i in range(start, len(mids) - horizon):
        w = mids[i - window:i]
        mean = sum(w) / len(w)
        mid = mids[i]
        prev = mids[i - 1]
        direction = 1.0 if mid > prev else (-1.0 if mid < prev else 0.0)
        xs.append([
            (mid - mean) / point,          # x0 deviation from mean
            (mid - mids[i - 1]) / point,   # x1 1-tick momentum
            (mid - mids[i - 3]) / point,   # x2 3-tick momentum
            (mid - mids[i - 7]) / point,   # x3 7-tick momentum
            direction,                     # x4 last direction
            spreads[i] / point,            # x5 spread in points
        ])
        ys.append((mids[i + horizon] - mid) / point)
    return xs, ys


def fit_standardizer(xs):
    n = len(xs)
    k = len(xs[0])
    means = [0.0] * k
    for x in xs:
        for i in range(k):
            means[i] += x[i]
    means = [m / n for m in means]
    vars_ = [0.0] * k
    for x in xs:
        for i in range(k):
            d = x[i] - means[i]
            vars_[i] += d * d
    # Floor std at KMIN_STD (== MlModel::kMinStd) so a near-constant feature
    # (e.g. spread) cannot produce a huge z; engine and trainer must agree.
    stds = [max(math.sqrt(v / n), KMIN_STD) for v in vars_]
    return means, stds


def standardize(x, means, stds):
    return [(xi - mu) / (sd if sd > KMIN_STD else 1.0)
            for xi, mu, sd in zip(x, means, stds)]


def train(xs, ys, l2=1e-3, epochs=300, lr=1e-2):
    """Ridge (L2) regression via full-batch gradient descent on standardised x."""
    if len(xs) < 50:
        raise SystemExit(f"need >= 50 samples, got {len(xs)}")
    k = len(xs[0])
    w = [0.0] * k
    b = 0.0
    n = len(xs)
    for _ in range(epochs):
        gw = [0.0] * k
        gb = 0.0
        for x, y in zip(xs, ys):
            err = b + sum(wi * xi for wi, xi in zip(w, x)) - y
            for i, xi in enumerate(x):
                gw[i] += err * xi
            gb += err
        # Ridge: add l2 on the weights (not the bias).
        w = [wi - lr * (gwi / n + l2 * wi) for wi, gwi in zip(w, gw)]
        b -= lr * (gb / n)
    return w, b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", help="tick CSV: receive_ns,symbol,bid,ask,...")
    ap.add_argument("--symbol", default=None, help="filter by symbol")
    ap.add_argument("--point", type=float, default=1e-5, help="point size (5-digit FX)")
    ap.add_argument("--window", type=int, default=32)
    ap.add_argument("--horizon", type=int, default=10)
    ap.add_argument("--l2", type=float, default=1e-3, help="Ridge L2 penalty")
    ap.add_argument("--out", default="model.json")
    a = ap.parse_args()

    mids, spreads = load_series(a.csv, a.symbol)
    xs, ys = build_rows(mids, spreads, a.point, a.window, a.horizon)
    if len(xs) < 50:
        raise SystemExit(
            f"only {len(xs)} usable samples after window/horizon trimming; "
            f"need >= 50. Export a longer tick range (or a smaller --window/"
            f"--horizon) — a thin file means little REAL tick history.")
    means, stds = fit_standardizer(xs)
    xs_z = [standardize(x, means, stds) for x in xs]
    w, b = train(xs_z, ys, l2=a.l2)
    model = {f"w{i}": round(v, 6) for i, v in enumerate(w)}
    model["mean"] = [round(v, 8) for v in means]
    model["std"] = [round(v, 8) for v in stds]
    model["b"] = round(b, 6)
    model["threshold"] = 1.0
    with open(a.out, "w") as f:
        json.dump(model, f, indent=2)
    print(f"model -> {a.out} ({len(xs)} samples, weights {len(w)}, "
          f"l2 {a.l2})")


if __name__ == "__main__":
    main()
