#!/usr/bin/env python3
"""Train a linear ML-alpha model on tick CSV data -> flat JSON weights.

Usage:
    python train_linear_alpha.py ticks.csv --window 32 --out model.json

CSV columns expected: receive_ns,symbol,bid,ask (TickWriter export format).

Output model format (flat JSON consumed by MlModel::load_file):
    {"w0":..., "w1":..., ..., "b":..., "threshold":...}

Features mirror MlAlphaStrategy::evaluate() EXACTLY:
    x0 = (mid - mean_window) / point        deviation
    x1 = (mid - mid[-3]) / point            short momentum
    x2 = (mid - mid[-7]) / point            long momentum
    x3 = 1 if mid rose vs the previous tick else 0
Label: forward N-tick return in points (default 10).

stdlib only — no numpy required.
"""
import argparse
import csv
import json


def load_series(path, symbol):
    mids = []
    with open(path, newline="") as f:
        reader = csv.reader(f)
        header = next(reader, None)
        if not header or header[0] != "receive_ns":
            raise SystemExit("CSV must start with: receive_ns,symbol,bid,ask,...")
        for row in reader:
            try:
                if symbol and row[1] != symbol:
                    continue
                mids.append((float(row[2]) + float(row[3])) / 2.0)
            except (ValueError, IndexError):
                continue
    return mids


def build_rows(mids, point, window, horizon):
    xs, ys = [], []
    for i in range(7, len(mids) - horizon):
        w = mids[i - window:i]
        mean = sum(w) / len(w)
        mid = mids[i]
        xs.append([
            (mid - mean) / point,
            (mid - mids[i - 3]) / point,
            (mid - mids[i - 7]) / point,
            1.0 if (mid - mids[i - 1]) > 0 else 0.0,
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

    mids = load_series(a.csv, a.symbol)
    xs, ys = build_rows(mids, a.point, a.window, a.horizon)
    w, b = train(xs, ys)
    model = {f"w{i}": round(v, 6) for i, v in enumerate(w)}
    model["b"] = round(b, 6)
    model["threshold"] = 1.0
    with open(a.out, "w") as f:
        json.dump(model, f, indent=2)
    print(f"model -> {a.out} ({len(xs)} samples, weights {len(w)})")


if __name__ == "__main__":
    main()
