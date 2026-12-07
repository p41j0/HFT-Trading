#!/usr/bin/env python3
"""Train a linear ML-alpha model on tick CSV data -> flat JSON weights.

Usage:
    python train_linear_alpha.py ticks.csv --window 32 --out model.json

CSV columns expected: receive_ns,symbol,bid,ask (TickWriter export format).

Output model format (flat JSON consumed by MlModel::load_file):
    {"w0":..., "w1":..., ..., "b":..., "threshold":...}

Features mirror MlAlphaStrategy::evaluate() EXACTLY (canonical 6-feature
hft::FeatureStore layout, M2):
    x0 = (mid - mean_window) / point        deviation
    x1 = (mid - mid[-1]) / point            1-tick momentum
    x2 = (mid - mid[-3]) / point            3-tick momentum
    x3 = (mid - mid[-7]) / point            7-tick momentum
    x4 = last tick direction (-1/0/+1)
    x5 = (ask - bid) / point                spread in points
Label: forward N-tick return in points (default 10).

stdlib only — no numpy required.
"""
import argparse
import csv
import json


def load_series(path, symbol):
    mids, spreads = [], []
    with open(path, newline="") as f:
        reader = csv.reader(f)
        header = next(reader, None)
        if not header or header[0] != "receive_ns":
            raise SystemExit("CSV must start with: receive_ns,symbol,bid,ask,...")
        for row in reader:
            try:
                if symbol and row[1] != symbol:
                    continue
                bid, ask = float(row[2]), float(row[3])
                mids.append((bid + ask) / 2.0)
                spreads.append(ask - bid)
            except (ValueError, IndexError):
                continue
    return mids, spreads


def build_rows(mids, spreads, point, window, horizon):
    xs, ys = [], []
    for i in range(7, len(mids) - horizon):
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


def train(xs, ys, epochs=200, lr=1e-4):
    if len(xs) < 50:
        raise SystemExit(f"need >= 50 samples, got {len(xs)}")
    w = [0.0] * len(xs[0])
    b = 0.0
    for _ in range(epochs):
        gw = [0.0] * len(w)
        gb = 0.0
        for x, y in zip(xs, ys):
            err = sum(wi * xi for wi, xi in zip(w, x)) + b - y
            for i, xi in enumerate(x):
                gw[i] += err * xi
            gb += err
        w = [wi - lr * gwi / len(xs) for wi, gwi in zip(w, gw)]
        b -= lr * gb / len(xs)
    return w, b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", help="tick CSV: receive_ns,symbol,bid,ask,...")
    ap.add_argument("--symbol", default=None, help="filter by symbol")
    ap.add_argument("--point", type=float, default=1e-5, help="point size (5-digit FX)")
    ap.add_argument("--window", type=int, default=32)
    ap.add_argument("--horizon", type=int, default=10)
    ap.add_argument("--out", default="model.json")
    a = ap.parse_args()

    mids, spreads = load_series(a.csv, a.symbol)
    xs, ys = build_rows(mids, spreads, a.point, a.window, a.horizon)
    w, b = train(xs, ys)
    model = {f"w{i}": round(v, 6) for i, v in enumerate(w)}
    model["b"] = round(b, 6)
    model["threshold"] = 1.0
    with open(a.out, "w") as f:
        json.dump(model, f, indent=2)
    print(f"model -> {a.out} ({len(xs)} samples, weights {len(w)})")


if __name__ == "__main__":
    main()
