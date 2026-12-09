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
                dta = float(row[6]) if len(row) > 6 else 0.0
                dtb = float(row[7]) if len(row) > 7 else 0.0
            except ValueError:
                continue
            rows.append((t, ba, aa, bb, ab, dta, dtb))
    return rows


def build(rows, point, Z, fee):
    """Returns (X, day_index, mid_gap_series). X rows: 8 features."""
    n = len(rows)
    X = []
    day = []
    hours = []
    win = deque()
    mg_hist = []
    gaps = []  # (gab, gba) per row for momentum
    for (t, ba, aa, bb, ab, dta, dtb) in rows:
        ma = (ba + aa) * 0.5
        mb = (bb + ab) * 0.5
        # Raw executable gaps. A constant fee subtracts equally from both and
        # cancels out of every label difference, so it must NOT be applied
        # here; net-of-cost is encoded in the convergence threshold instead.
        gab = (bb - aa) / point
        gba = (ba - ab) / point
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
        X.append([gab, gba, mg, z, (aa - ba) / point, (ab - bb) / point,
                  dta / 1000.0,            # latency A stale vs B, ms (signed)
                  math.log1p(abs(dta) / 1000.0),  # log latency, bounded
                  dtb / 1000.0])           # B tick interval, ms (velocity)
        gaps.append((gab, gba))
        sec = t // 1_000_000_000
        day.append(sec // 86400)
        X[-1] = X[-1]  # keep
        hours.append((sec % 86400) // 3600)
    # gap momentum (10 rows)
    for i in range(n):
        j = i - 10
        if j >= 0:
            X[i].append(gaps[i][0] - gaps[j][0])
            X[i].append(gaps[i][1] - gaps[j][1])
        else:
            X[i].append(0.0)
            X[i].append(0.0)
    return X, day, hours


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


def run(path, point, H, MC, fee, Z, stride=1):
    rows = load(path)
    X, day, hours = build(rows, point, Z, 0.0)
    gaps = [(x[0], x[1]) for x in X]
    # Net-of-cost: a trade is only a genuine +1 if the gap closes by MORE than
    # the round-trip cost, so require convergence >= fee + margin. A plain
    # subtraction of fee from both gaps would cancel and do nothing.
    net_mc = MC + fee
    ys = labels(X, gaps, H, net_mc)
    udays = sorted(set(day))
    print(f"{path}: rows={len(X)} days={len(udays)} "
          f"+1={sum(1 for y in ys if y>0)}/{len(ys)} "
          f"(net converge >= {net_mc:g} pts)")

    # Sessions (UTC): Asia 0-7, London 7-12,Overlap 12-16, NY 16-21, Late 21-24
    def session(h):
        if h < 7:
            return "Asia"
        if h < 12:
            return "London"
        if h < 16:
            return "Overlap"
        if h < 21:
            return "NY"
        return "Late"

    out = []
    # per-session aggregate: list of AUC across test days
    sess_auc = {}
    for k in range(1, len(udays)):
        tr = [i for i in range(0, len(ys), stride) if day[i] in udays[:k]]
        te_all = [i for i in range(0, len(ys), stride) if day[i] == udays[k]]
        if len(tr) < 100 or len(te_all) < 100:
            continue
        mean, std = standardize_fit(X, tr)
        w, b = train(X, ys, tr, mean, std, epochs=60)

        def score_of(i):
            xi = X[i]
            s = b
            for kk in range(len(w)):
                s += w[kk] * (xi[kk] - mean[kk]) / std[kk]
            return s

        dd = dt.datetime.fromtimestamp(udays[k] * 86400,
                                       dt.timezone.utc).strftime("%Y-%m-%d")
        a_all = auc_rank([score_of(i) for i in te_all],
                         [ys[i] for i in te_all])
        out.append((dd, a_all, len(te_all)))
        line = [f"  test {dd} all AUC={a_all:.4f} n={len(te_all)}"]
        for sname in ("Asia", "London", "Overlap", "NY", "Late"):
            te = [i for i in te_all if session(hours[i]) == sname]
            if len(te) < 80:
                continue
            a = auc_rank([score_of(i) for i in te],
                         [ys[i] for i in te])
            sess_auc.setdefault(sname, []).append(a)
            line.append(f"{sname}={a:.3f}({len(te)})")
        print("  ".join(line))
    print("session summary (mean AUC across test days, days>0.55):")
    for sname in ("Asia", "London", "Overlap", "NY", "Late"):
        v = [x for x in sess_auc.get(sname, []) if x == x]
        if v:
            print(f"  {sname:8s} mean={sum(v)/len(v):.4f} "
                  f"min={min(v):.4f} max={max(v):.4f} "
                  f"({sum(1 for x in v if x>0.55)}/{len(v)} >0.55)")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pair_csv")
    ap.add_argument("--point", type=float, required=True)
    ap.add_argument("--horizon", type=int, default=60)
    ap.add_argument("--min-converge", type=float, default=10.0)
    ap.add_argument("--fee-points", type=float, default=0.0)
    ap.add_argument("--z-window", type=int, default=96)
    ap.add_argument("--stride", type=int, default=1,
                    help="subsample every Nth row (speed on huge files)")
    a = ap.parse_args()
    res = run(a.pair_csv, a.point, a.horizon, a.min_converge, a.fee_points,
              a.z_window, max(1, a.stride))
    aucs = [r[1] for r in res if r[1] == r[1]]
    if aucs:
        print(f"summary: mean AUC={sum(aucs)/len(aucs):.4f} "
              f"min={min(aucs):.4f} max={max(aucs):.4f} "
              f"({sum(1 for x in aucs if x>0.55)}/{len(aucs)} days >0.55)")


if __name__ == "__main__":
    main()
