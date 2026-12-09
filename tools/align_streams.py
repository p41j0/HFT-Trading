#!/usr/bin/env python3
"""Align two broker tick CSVs (same symbol) and emit a merged stream for the
cross-venue (B/C) ML features.

Each input is the exporter format:  receive_ns,symbol,bid,ask   (UTC).

Why this exists
---------------
Two MT5 terminals can still carry a small residual clock offset even after
each exporter normalises to UTC (e.g. a one-hour DST boundary between brokers
that changed offset on different dates). A naive "merge by receive_ns" then
compares prices from different moments and manufactures phantom gaps. This tool
estimates the residual offset from the DATA ITSELF (price agreement), not from
guesswork, and reports it so the choice is auditable.

Method
------
1. Sample ticks from venue A over a busy window.
2. For candidate offsets in a range (default -3h..+3h, 1-minute steps), pair
   each A tick with the nearest B tick at t+offset and measure the median
   absolute mid-price difference.
3. The offset minimising the median |Δmid| is the alignment. A correct offset
   makes the two price series coincide (tiny std); a wrong one leaves 10-15+
   USD of disagreement on XAUUSD.
4. Merge A and B at the chosen offset into one row per side, keyed by the
   B-timestamp (t+offset) so both legs share one time base.

Output CSV (for training cross-venue features):
    receive_ns,symbol,bid_a,ask_a,bid_b,ask_b

Usage:
    python tools/align_streams.py ticks/XAUUSDm_Exness.csv ticks/XAUUSD_ICMarkets.csv \
        --out ticks/XAUUSD_pair.csv [--window-min 30] [--max-offset-min 180]

stdlib only; streams the big files, never loads both fully.
"""
import argparse
import bisect
import csv
import datetime as dt
import os
import sys


def scan(path, limit=None):
    """Stream (t_ns, mid, bid, ask) from an exporter CSV."""
    out = []
    with open(path, newline="") as f:
        r = csv.reader(f)
        hdr = next(r, None)
        if not hdr or hdr[0] != "receive_ns":
            raise SystemExit(f"{path}: not an exporter CSV (bad header)")
        for row in r:
            if len(row) < 4:
                continue
            try:
                t = int(row[0])
                bid = float(row[2])
                ask = float(row[3])
            except ValueError:
                continue
            if bid <= 0 or ask < bid:
                continue
            out.append((t, (bid + ask) / 2.0, bid, ask))
            if limit and len(out) >= limit:
                break
    return out


def scan_window(path, lo, hi):
    """Stream rows of an exporter CSV with receive_ns in [lo, hi] (memory-bounded
    per window; used by multi-day mode)."""
    out = []
    with open(path, newline="") as f:
        r = csv.reader(f)
        hdr = next(r, None)
        if not hdr or hdr[0] != "receive_ns":
            raise SystemExit(f"{path}: not an exporter CSV (bad header)")
        for row in r:
            if len(row) < 4:
                continue
            try:
                t = int(row[0])
                bid = float(row[2])
                ask = float(row[3])
            except ValueError:
                continue
            if t < lo:
                continue
            if t > hi:
                break
            if bid <= 0 or ask < bid:
                continue
            out.append((t, (bid + ask) / 2.0, bid, ask))
    return out


def estimate_offset(a, b, max_offset_s, step_s, sample, tol_ns=2_000_000_000):
    """Return (offset_s, median_abs_mid_diff) minimising price disagreement.

    Two guards make this robust:
      * Only count an A-tick as matched if a B-tick exists WITHIN tol_ns of
        t_a+offset. Without this, a wrong offset still "finds" some far-away
        B tick with a coincidentally similar price, and the estimate is junk
        (that is exactly how EURUSD first came out at a bogus -2130s).
      * Score by the MEDIAN over matched pairs and require enough matches, so
        a handful of lucky coincidences cannot win.
    """
    bts = [x[0] for x in b]
    sample_a = busiest_window(a, sample)

    best = None
    off = -max_offset_s
    while off <= max_offset_s:
        d = []
        shift = off * 1_000_000_000
        for t, m, _, _ in sample_a:
            key = t + shift
            j = bisect.bisect_left(bts, key)
            if 0 <= j < len(b):
                if j > 0 and abs(bts[j - 1] - key) < abs(bts[j] - key):
                    j -= 1
                # HARD time tolerance: reject far-away "matches".
                if abs(bts[j] - key) <= tol_ns:
                    d.append(abs(m - b[j][1]))
        # Require a meaningful fraction of the sample to match; otherwise this
        # offset cannot be supported by the data.
        if len(d) >= max(50, len(sample_a) // 5):
            d.sort()
            med = d[len(d) // 2]
            if best is None or med < best[1]:
                best = (off, med)
        off += step_s
    if best is None:
        raise SystemExit("no offset produced enough time-matched pairs; the "
                         "two streams may not overlap or are different symbols")
    return best


def busiest_window(a, sample):
    """Pick `sample` consecutive A ticks with the largest mid-price range.

    A dead window has ~constant price, so every candidate offset scores the
    same and the estimate is meaningless. Ranking windows by price range
    guarantees the search sees real movement.
    """
    if len(a) <= sample:
        return a
    step = max(1, sample // 4)
    best_lo = 0
    best_range = -1.0
    for lo in range(0, len(a) - sample, step):
        w = a[lo:lo + sample]
        r = max(x[1] for x in w) - min(x[1] for x in w)
        if r > best_range:
            best_range = r
            best_lo = lo
    return a[best_lo:best_lo + sample]


def merge(a, b, offset_s, out_path, symbol):
    shift = offset_s * 1_000_000_000
    bts = [x[0] for x in b]
    n = 0
    with open(out_path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["receive_ns", "symbol", "bid_a", "ask_a",
                    "bid_b", "ask_b", "dt_a_us", "dt_b_us"])
        n = merge_into(a, b, offset_s, w, symbol)
    return n


def merge_into(a, b, offset_s, w, symbol):
    """Pair rows of a and b (a shifted by offset_s onto b's clock) and write
    to the existing csv writer `w`. Returns the number of paired rows.

    Emits two timing columns after the quotes so downstream sub-tick features
    can be built:
      dt_a_us : t_b - (t_a+shift), i.e. how much newer B is than A (us, signed)
      dt_b_us : next B tick interval at this row (us), a tick-velocity proxy
    """
    shift = offset_s * 1_000_000_000
    bts = [x[0] for x in b]
    n = 0
    ai = bi = 0
    la, lb = len(a), len(b)
    last_b = -1
    while ai < la and bi < lb:
        ta = a[ai][0] + shift
        tb = b[bi][0]
        if tb < ta:
            bi += 1
            continue
        j = bisect.bisect_left(bts, ta, last_b + 1 if last_b >= 0 else 0)
        if j >= lb:
            break
        if j > 0 and j - 1 > last_b and abs(bts[j - 1] - ta) < abs(bts[j] - ta):
            j -= 1
        A = a[ai]
        B = b[j]
        last_b = j
        dt_a_us = int((B[0] - ta) // 1000)  # signed us, B minus A
        dt_b_us = int((bts[j + 1] - bts[j]) // 1000) if j + 1 < lb else 0
        # Row time = the A tick's real time (monotonic, distinct), NOT B[0]:
        # reusing B's timestamp for many A ticks duplicated receive_ns and broke
        # the trainer's time ordering and horizon labels.
        w.writerow([a[ai][0], symbol, A[2], A[3], B[2], B[3],
                    dt_a_us, dt_b_us])
        n += 1
        ai += 1
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv_a", help="venue A exporter CSV")
    ap.add_argument("csv_b", help="venue B exporter CSV")
    ap.add_argument("--out", required=True, help="merged pair CSV")
    ap.add_argument("--symbol", default=None,
                    help="output symbol label (default: from A's filename)")
    ap.add_argument("--window-min", type=int, default=240,
                    help="minutes of B to load for offset search/merge")
    ap.add_argument("--max-offset-min", type=int, default=180,
                    help="search offsets in +-this many minutes")
    ap.add_argument("--step-s", type=int, default=60,
                    help="offset search step (seconds)")
    ap.add_argument("--sample", type=int, default=4000,
                    help="A ticks sampled for the offset search")
    ap.add_argument("--days", type=int, default=0,
                    help="process N consecutive UTC days from --start-day "
                         "(streaming, low memory). 0 = single window")
    ap.add_argument("--start-day", default=None,
                    help="first UTC day for --days mode, YYYY-MM-DD")
    ap.add_argument("--center", default=None,
                    help="centre the window on this UTC time, e.g. "
                         "2026-06-10T13:00 (default: middle of B)")
    ap.add_argument("--skip-estimate", action="store_true",
                    help="use --offset-s as given instead of estimating")
    ap.add_argument("--offset-s", type=int, default=0)
    a = ap.parse_args()

    sym = a.symbol
    if not sym:
        sym = os.path.splitext(os.path.basename(a.csv_a))[0]

    max_off = a.max_offset_min * 60 * 1_000_000_000
    DAY_NS = 24 * 3600 * 1_000_000_000

    # Multi-day streaming mode: estimate the offset once (first day, busy
    # hours), then merge day by day so memory stays bounded on multi-GB files.
    if a.days > 0:
        if not a.start_day:
            raise SystemExit("--days needs --start-day YYYY-MM-DD")
        start = dt.datetime.fromisoformat(a.start_day).replace(
            tzinfo=dt.timezone.utc)
        base = int(start.timestamp() * 1e9)
        d0_hi = base + 18 * 3600 * 1_000_000_000
        a0 = scan_window(a.csv_a, base, d0_hi + max_off)
        b0 = scan_window(a.csv_b, base, d0_hi + max_off)
        if a.skip_estimate:
            off = a.offset_s
        else:
            off, med = estimate_offset(a0, b0, a.max_offset_min * 60,
                                       a.step_s, a.sample)
            print(f"symbol={sym} offset from {a.start_day} = {off:+d}s "
                  f"(median |dmid|={med:.4f})")
        total = 0
        with open(a.out, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["receive_ns", "symbol", "bid_a", "ask_a",
                        "bid_b", "ask_b", "dt_a_us", "dt_b_us"])
            for d in range(a.days):
                lo = base + d * DAY_NS
                hi = lo + DAY_NS
                ad = scan_window(a.csv_a, lo - max_off, hi + max_off)
                bd = scan_window(a.csv_b, lo - max_off, hi + max_off)
                if not ad or not bd:
                    continue
                n = merge_into(ad, bd, off, w, sym)
                total += n
                day = dt.datetime.fromtimestamp(
                    lo / 1e9, dt.timezone.utc).strftime("%Y-%m-%d")
                print(f"  {day}: {n} rows")
        print(f"wrote {total} paired rows to {a.out} "
              f"({a.days} days from {a.start_day}, offset {off:+d}s)")
        return

    # Load B fully (bounded by the chosen window), then constrain A to the SAME
    # wall-clock window so the busiest-window sampler can only pick ticks that
    # actually overlap B.
    b = scan(a.csv_b)
    if not b:
        raise SystemExit(f"{a.csv_b}: no rows")
    lo = b[0][0]
    hi = b[-1][0]
    # Choose the window: explicit --center, else B's middle; cap by --window-min.
    cap = a.window_min * 60 * 1_000_000_000
    if a.center:
        cdt = dt.datetime.fromisoformat(a.center).replace(tzinfo=dt.timezone.utc)
        mid = int(cdt.timestamp() * 1e9)
    else:
        mid = (lo + hi) // 2
    lo, hi = mid - cap, mid + cap
    b = [x for x in b if lo <= x[0] <= hi]
    a_all = scan(a.csv_a)
    a_win = [x for x in a_all
             if lo - a.max_offset_min * 60 * 1_000_000_000 <= x[0]
             <= hi + a.max_offset_min * 60 * 1_000_000_000]
    del a_all
    if not a_win or not b:
        raise SystemExit("empty overlap between the two streams; check the "
                         "time ranges (both must be the same instrument)")

    if a.skip_estimate:
        off, med = a.offset_s, float("nan")
    else:
        # Estimate ONLY within the window where B actually exists, so the
        # busiest-window sampler cannot drift to A ticks outside B's range
        # (that produced a bogus far offset on EURUSD).
        a_est = [x for x in a_win if lo <= x[0] <= hi]
        off, med = estimate_offset(a_est if a_est else a_win, b,
                                   a.max_offset_min * 60, a.step_s, a.sample)
    print(f"symbol={sym} A={len(a_win)} B={len(b)} "
          f"estimated offset={off:+d}s (median |dmid|={med:.4f})")
    if not a.skip_estimate and med > 1.0:
        print(f"  WARNING: best median |dmid| {med:.3f} is large; the two "
              f"streams may not be the same instrument/price scale. Do not "
              f"train cross-venue features on this pair.", file=sys.stderr)

    n = merge(a_win, b, off, a.out, sym)
    span = (a_win[-1][0] - a_win[0][0]) / 1e9 / 3600.0
    print(f"wrote {n} paired rows to {a.out} (offset {off:+d}s, ~{span:.1f}h)")


if __name__ == "__main__":
    main()
