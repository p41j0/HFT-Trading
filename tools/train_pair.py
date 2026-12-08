#!/usr/bin/env python3
"""Train a cross-venue (pair) linear alpha from an aligned pair CSV.

Input: the output of tools/align_streams.py —
    receive_ns,symbol,bid_a,ask_a,bid_b,ask_b

This is the "C" model: instead of scoring one venue's own price history
(MlAlphaStrategy's single-venue 4/6-feature model), it scores the RELATIONSHIP
between two venues (fast vs slow, or broker A vs broker B). Features are
executable-quote gaps, so the model only sees what a taker could actually act
on.

Features (all in points, per-venue spread included):
    x0  gap_a_to_b  = (bid_b - ask_a) / point   buy A / sell B
    x1  gap_b_to_a  = (bid_a - ask_b) / point   buy B / sell A
    x2  mid_gap     = (mid_a - mid_b) / point   signed mid difference
    x3  z_mid_gap   = (mid_gap - rolling_mean) / rolling_std
    x4  spread_a    = (ask_a - bid_a) / point
    x5  spread_b    = (ask_b - bid_b) / point

Label (gap convergence, the right target — not raw PnL):
    Looking `horizon` rows ahead, does the executable gap in the profitable
    direction shrink by at least `--min-converge-points`?
      +1 if max(gap_a_to_b, gap_b_to_a) at entry closes by >= that amount
      -1 otherwise
    This directly matches what the gap engine tries to harvest: a wide
    executable gap that reverts.

Output: flat JSON read by MlModel::load_file (w0..w5, mean, std, b, threshold)
plus a `layout` tag = "pair" so the engine can refuse to load it into a
single-venue MlAlphaStrategy by mistake.

stdlib only.
"""
import argparse
import csv
import json
import math

KMIN_STD = 1e-3  # must match MlModel::kMinStd


def load_pair(path):
    rows = []
    with open(path, newline="") as f:
        r = csv.reader(f)
        hdr = next(r, None)
        need = ["receive_ns", "bid_a", "ask_a", "bid_b", "ask_b"]
        if not hdr or any(h not in hdr for h in need):
            raise SystemExit("pair CSV must have: " + ",".join(need))
        ia, ib_ = hdr.index("ask_a"), hdr.index("ask_b")
        iba, ibb = hdr.index("bid_a"), hdr.index("bid_b")
        for row in r:
            try:
                bid_a, ask_a = float(row[iba]), float(row[ia])
                bid_b, ask_b = float(row[ibb]), float(row[ib_])
            except (ValueError, IndexError):
                continue
            if bid_a <= 0 or bid_b <= 0:
                continue
            rows.append((bid_a, ask_a, bid_b, ask_b))
    return rows


def build_features(rows, point, z_window):
    """Return (feature_rows, mid_gaps). Features per row; mid_gaps for labels."""
    xs = []
    mid_gaps = []
    # running sums for a simple rolling mean/std of mid_gap (window z_window)
    win = []
    for (bid_a, ask_a, bid_b, ask_b) in rows:
        mid_a = (bid_a + ask_a) / 2.0
        mid_b = (bid_b + ask_b) / 2.0
        gap_ab = (bid_b - ask_a) / point
        gap_ba = (bid_a - ask_b) / point
        mid_gap = (mid_a - mid_b) / point
        win.append(mid_gap)
        if len(win) > z_window:
            win.pop(0)
        mean = sum(win) / len(win)
        var = sum((v - mean) ** 2 for v in win) / len(win)
        sd = math.sqrt(var) if var > 0 else 0.0
        z = (mid_gap - mean) / sd if sd > 0 else 0.0
        spread_a = (ask_a - bid_a) / point
        spread_b = (ask_b - bid_b) / point
        xs.append([gap_ab, gap_ba, mid_gap, z, spread_a, spread_b])
        mid_gaps.append(mid_gap)
    return xs, mid_gaps


def build_labels(xs, horizon, min_converge):
    """+1 if the best executable gap at entry closes by >= min_converge
    points within `horizon` rows; -1 otherwise. Drops the tail with no horizon."""
    ys = []
    n = len(xs)
    for i in range(n - horizon):
        gap_ab = xs[i][0]
        gap_ba = xs[i][1]
        best_dir = 0  # 0 = A->B (gap_ab), 1 = B->A (gap_ba)
        entry = gap_ab
        if gap_ba > gap_ab:
            best_dir = 1
            entry = gap_ba
        # The gap closes if, within the horizon, the SAME directional gap drops
        # by min_converge from entry.
        closed = False
        for j in range(i + 1, i + 1 + horizon):
            g = xs[j][best_dir]
            if entry - g >= min_converge:
                closed = True
                break
        ys.append(1.0 if closed else -1.0)
    return ys


def fit_standardizer(xs):
    n = len(xs)
    k = len(xs[0])
    means = [sum(x[i] for x in xs) / n for i in range(k)]
    stds = []
    for i in range(k):
        var = sum((x[i] - means[i]) ** 2 for x in xs) / n
        stds.append(max(math.sqrt(var), KMIN_STD))
    return means, stds


def standardize(x, means, stds):
    return [(xi - m) / s for xi, m, s in zip(x, means, stds)]


def train_ridge(xs_z, ys, l2=1e-3, epochs=400, lr=1e-2):
    if len(xs_z) < 50:
        raise SystemExit(f"only {len(xs_z)} samples; need >= 50 (widen/fix "
                         f"the pair, or reduce horizon)")
    k = len(xs_z[0])
    w = [0.0] * k
    b = 0.0
    n = len(xs_z)
    for _ in range(epochs):
        gw = [0.0] * k
        gb = 0.0
        for x, y in zip(xs_z, ys):
            err = b + sum(wi * xi for wi, xi in zip(w, x)) - y
            for i, xi in enumerate(x):
                gw[i] += err * xi
            gb += err
        w = [wi - lr * (gwi / n + l2 * wi) for wi, gwi in zip(w, gw)]
        b -= lr * (gb / n)
    return w, b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pair_csv", help="align_streams.py output")
    ap.add_argument("--point", type=float, default=0.01,
                    help="point size (XAUUSD 0.01, EURUSD 0.00001)")
    ap.add_argument("--horizon", type=int, default=5,
                    help="rows ahead to check gap convergence")
    ap.add_argument("--min-converge-points", type=float, default=5.0,
                    help="gap must shrink by this many points to label +1")
    ap.add_argument("--z-window", type=int, default=64)
    ap.add_argument("--l2", type=float, default=1e-3)
    ap.add_argument("--out", default="pair_model.json")
    a = ap.parse_args()

    rows = load_pair(a.pair_csv)
    if len(rows) < a.horizon + 50:
        raise SystemExit(f"pair CSV too short ({len(rows)} rows)")
    xs, _ = build_features(rows, a.point, a.z_window)
    ys = build_labels(xs, a.horizon, a.min_converge_points)
    xs = xs[:len(ys)]  # drop the tail without a label
    pos = sum(1 for y in ys if y > 0)
    print(f"rows {len(xs)}, label +1 {pos} / -1 {len(ys)-pos}")

    means, stds = fit_standardizer(xs)
    xs_z = [standardize(x, means, stds) for x in xs]
    w, b = train_ridge(xs_z, ys, l2=a.l2)
    model = {f"w{i}": round(v, 6) for i, v in enumerate(w)}
    model["mean"] = [round(v, 8) for v in means]
    model["std"] = [round(v, 8) for v in stds]
    model["b"] = round(b, 6)
    model["threshold"] = 1.0
    model["layout"] = "pair"
    with open(a.out, "w") as f:
        json.dump(model, f, indent=2)
    print(f"pair model -> {a.out} (weights {len(w)}, l2 {a.l2}, "
          f"horizon {a.horizon}, min_converge {a.min_converge_points}pts)")


if __name__ == "__main__":
    main()
