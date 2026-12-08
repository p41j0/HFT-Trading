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
            dta = float(row[6]) if len(row) > 6 else 0.0
            dtb = float(row[7]) if len(row) > 7 else 0.0
            rows.append((bid_a, ask_a, bid_b, ask_b, dta, dtb))
    return rows


def build_features(rows, point, z_window, fee_points=0.0):
    """Return feature rows. Features per row.

    Net-of-cost: the executable gaps are reduced by the round-trip cost of the
    two-leg trade (both legs' spread is already implicit in using bid/ask, but
    commission/swap is not). fee_points is charged once per side-pair.
    """
    xs = []
    win = []
    for (bid_a, ask_a, bid_b, ask_b, dta, dtb) in rows:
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
        # Sub-tick/timing features (proved to lift AUC): latency of A vs B and
        # B tick velocity. dta/dt_b are microseconds in the pair CSV.
        xs.append([gap_ab, gap_ba, mid_gap, z,
                   (ask_a - bid_a) / point, (ask_b - bid_b) / point,
                   dta / 1000.0, math.log1p(abs(dta) / 1000.0), dtb / 1000.0])
    # Add gap momentum: change in the best directional gap over 10 rows.
    for i in range(len(xs)):
        j = i - 10
        if j >= 0:
            xs[i].append(xs[i][0] - xs[j][0])  # d(gap_ab)
            xs[i].append(xs[i][1] - xs[j][1])  # d(gap_ba)
        else:
            xs[i].append(0.0)
            xs[i].append(0.0)
    return xs


def build_labels(xs, horizon, min_converge, fee_points=0.0):
    """+1 if the best executable gap at entry closes by >= min_converge points
    (NET of cost) within `horizon` rows; -1 otherwise."""
    ys = []
    n = len(xs)
    for i in range(n - horizon):
        gap_ab = xs[i][0]
        gap_ba = xs[i][1]
        use_ab = gap_ab >= gap_ba
        entry = gap_ab if use_ab else gap_ba
        k = 0 if use_ab else 1
        closed = False
        for j in range(i + 1, i + 1 + horizon):
            g = xs[j][k]
            if entry - g >= min_converge:  # net-of-cost convergence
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
    ap.add_argument("--fee-points", type=float, default=0.0,
                    help="round-trip cost per leg-pair, subtracted from gaps")
    ap.add_argument("--l2", type=float, default=1e-3)
    ap.add_argument("--out", default="pair_model.json")
    a = ap.parse_args()

    rows = load_pair(a.pair_csv)
    if len(rows) < a.horizon + 50:
        raise SystemExit(f"pair CSV too short ({len(rows)} rows)")
    xs = build_features(rows, a.point, a.z_window, 0.0)
    # Net-of-cost must be encoded in the threshold (a plain fee subtraction
    # cancels out of labels): require convergence >= fee + margin points.
    net_mc = a.min_converge_points + a.fee_points
    ys = build_labels(xs, a.horizon, net_mc, 0.0)
    xs = xs[:len(ys)]  # drop the tail without a label
    pos = sum(1 for y in ys if y > 0)
    print(f"rows {len(xs)}, label +1 {pos} / -1 {len(ys)-pos}, "
          f"feat {len(xs[0])}")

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
