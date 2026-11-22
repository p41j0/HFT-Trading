#!/usr/bin/env python3
"""Scan a .tfx tick file and summarize per-symbol price ranges.

Usage: python scan_tfx.py <file.tfx> [--min-usd N]
Record layout (64 bytes, after a 16-byte TFW1 header):
  u64 recv_ns | u64 exch_ns | u32 venue | char[12] symbol | i64 bid | i64 ask
  | f64 bid_size | f64 ask_size   (prices in Px units, 1e-8 = 1 USD cent/1e2)
"""
import struct
import sys
from collections import defaultdict

def main():
    path = sys.argv[1]
    min_usd = float(sys.argv[sys.argv.index("--min-usd") + 1]) if "--min-usd" in sys.argv else 0.0
    data = open(path, "rb").read()
    if data[:4] != b"TFW1":
        print("not a TFW1 file"); return
    recs = (len(data) - 16) // 64
    stats = defaultdict(lambda: [0, None, None])
    for i in range(recs):
        off = 16 + i * 64
        sym = data[off + 20: off + 32].rstrip(b"\x00").decode("ascii", "replace")
        bid = struct.unpack_from("<q", data, off + 32)[0]
        s = stats[sym]
        s[0] += 1
        if bid > 0:
            s[1] = bid if s[1] is None else min(s[1], bid)
            s[2] = bid if s[2] is None else max(s[2], bid)
    print(f"records={recs}, distinct symbols={len(stats)}")
    for sym, (n, lo, hi) in sorted(stats.items()):
        lo_usd = (lo or 0) / 1e8
        hi_usd = (hi or 0) / 1e8
        flag = " <-- BTC range" if hi_usd >= min_usd else ""
        print(f"{sym:>12}: n={n:>7}  bid {lo_usd:>12.2f} .. {hi_usd:>12.2f} USD{flag}")

if __name__ == "__main__":
    main()
