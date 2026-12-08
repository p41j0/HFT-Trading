#!/usr/bin/env python3
"""Fast walk-forward evaluator for pair models (no numpy required).

Splits a multi-day pair CSV by UTC day, trains on all days before the test day,
and reports out-of-sample AUC of the linear score for the +1 (gap closes) vs
-1 (gap widens) label. AUC is computed by rank (O(n log n)), not O(pos*neg).

Also compares a few fee thresholds so you can see whether any config clears the
cost bar. Prints per-day AUC; a config is only promising if AUC stays > 0.55
on EVERY test day.

Usage:
    python tools/eval_pair.py ticks/EURUSD_pair_5d.csv --point 0.00001 \
        --horizon 60 --min-converge 10 --fee-points 8
"""
import argparse
import csv
import datetime as dt
import math
from collections import deque


def load(f):
    rows = []
    with open(f) as fh:
        r = csv.reader(fh)
        next(r, None)
        for row in r:
            if len(row) < 6:
                continue
            try:
                t = int(row[0])
                ba = float(row[2]); aa = float(row[3])
                bb = float(row[4]); ab = float(row[5])
            except ValueError:
                continue
            rows.append((t, ba, aa, bb, ab))
    return rows


def build(rows, point, Z, fee):
    """Returns (X, day_index, mid_gap_series). X rows: 8 features."""
    n = len(rows)
    X = []
    day = []
    win = deque()
    mg_hist = []
    gaps = []  # (gab, gba) per row for momentum
    for (t, ba, aa, bb, ab) in rows:
        ma = (ba + aa) * 0.5
        mb = (bb + ab) * 0.5
        gab = (bb - aa) / point - fee
        gba = (ba - ab) / point - fee
        mg = (ma - mb) / point
        win.append(mg)
        if len(win) > Z:
            win.popleft()
        s = 0.0
        for v in win:
            s += v
        m = s / len(win)
        var = 0.0
        for v in win:
            d = v - m
            var += d * d
        sd = math.sqrt(var / len(win))
        z = (mg - m) / sd if sd > 0 else 0.0
        X.append([gab, gba, mg, z, (aa - ba) / point, (ab - bb) / point])
        gaps.append((gab, gba))
        day.append(int((t // 1_000_000_000) // 86400))
    # gap momentum (10 rows)
    for i in range(n):
        j = i - 10
        if j >= 0:
            X[i].append(gaps[i][0] - gaps[j][0])
            X[i].append(gaps[i][1] - gaps[j][1])
        else:
            X[i].append(0.0)
            X[i].append(0.0)
    return X, day


def labels(X, gaps, H, MC):
    ys = []
    n = len(X)
    for i in range(n - H):
        use = gaps[i][0] >= gaps[i][1]
        e = gaps[i][0] if use else gaps[i][1]
        k = 0 if use else 1
        lab = -1.0
        for j in range(i + 1, i + 1 + H):
            if e - gaps[j][k] >= MC:
                lab = 1.0
                break
        ys.append(lab)
    return ys


def standardize_fit(X, idx):
    n = len(X[0])
    N = len(idx)
    mean = [0.0] * n
    for i in idx:
        xi = X[i]
        for k in range(n):
            mean[k] += xi[k]
    mean = [v / N for v in mean]
    var = [0.0] * n
    for i in idx:
        xi = X[i]
        for k in range(n):
            d = xi[k] - mean[k]
            var[k] += d * d
    std = [max(math.sqrt(v / N), 1e-3) for v in var]
    return mean, std


def train(X, ys, idx, mean, std, epochs=120, lr=2e-2, l2=1e-3):
    n = len(X[0])
    w = [0.0] * n
    b = 0.0
    N = len(idx)
    for _ in range(epochs):
        gw = [0.0] * n
        gb = 0.0
        for i in idx:
            xi = X[i]
            s = b
            for k in range(n):
                s += w[k] * (xi[k] - mean[k]) / std[k]
            err = s - ys[i]
            for k in range(n):
                gw[k] += err * (xi[k] - mean[k]) / std[k]
            gb += err
        for k in range(n):
            w[k] -= lr * (gw[k] / N + l2 * w[k])
        b -= lr * (gb / N)
    return w, b


def auc_rank(score, label):
    """AUC via rank-sum (Mann-Whitney). O(n log n)."""
    pairs = sorted(zip(score, label))
    ranks = [0.0] * len(pairs)
    i = 0
    while i < len(pairs):
        j = i
        while j + 1 < len(pairs) and pairs[j + 1][0] == pairs[i][0]:
            j += 1
        avg = (i + j) / 2.0 + 1.0
        for k in range(i, j + 1):
            ranks[k] = avg
        i = j + 1
    npos = sum(1 for _, l in pairs if l > 0)
    nneg = len(pairs) - npos
    if npos == 0 or nneg == 0:
        return float("nan")
    rsum = sum(ranks[k] for k in range(len(pairs)) if pairs[k][1] > 0)
    return (rsum - npos * (npos + 1) / 2.0) / (npos * nneg)


def run(path, point, H, MC, fee, Z):
    rows = load(path)
    X, day = build(rows, point, Z, fee)
    gaps = [(x[0], x[1]) for x in X]
    ys = labels(X, gaps, H, MC)
    udays = sorted(set(day))
    print(f"{path}: rows={len(X)} days={len(udays)} "
          f"+1={sum(1 for y in ys if y>0)}/{len(ys)}")
    out = []
    for k in range(1, len(udays)):
        tr = [i for i in range(len(ys)) if day[i] in udays[:k]]
        te = [i for i in range(len(ys)) if day[i] == udays[k]]
        if len(tr) < 100 or len(te) < 100:
            continue
        mean, std = standardize_fit(X, tr)
        w, b = train(X, ys, tr, mean, std)
        sc = []
        lb = []
        for i in te:
            xi = X[i]
            s = b
            for kk in range(len(w)):
                s += w[kk] * (xi[kk] - mean[kk]) / std[kk]
            sc.append(s)
            lb.append(ys[i])
        a = auc_rank(sc, lb)
        dd = dt.datetime.fromtimestamp(udays[k] * 86400,
                                       dt.timezone.utc).strftime("%Y-%m-%d")
        out.append((dd, a, len(te)))
        print(f"  test {dd} AUC={a:.4f} n={len(te)}")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pair_csv")
    ap.add_argument("--point", type=float, required=True)
    ap.add_argument("--horizon", type=int, default=60)
    ap.add_argument("--min-converge", type=float, default=10.0)
    ap.add_argument("--fee-points", type=float, default=0.0)
    ap.add_argument("--z-window", type=int, default=96)
    a = ap.parse_args()
    res = run(a.pair_csv, a.point, a.horizon, a.min_converge, a.fee_points,
              a.z_window)
    aucs = [r[1] for r in res if r[1] == r[1]]
    if aucs:
        print(f"summary: mean AUC={sum(aucs)/len(aucs):.4f} "
              f"min={min(aucs):.4f} max={max(aucs):.4f} "
              f"({sum(1 for x in aucs if x>0.55)}/{len(aucs)} days >0.55)")


if __name__ == "__main__":
    main()
