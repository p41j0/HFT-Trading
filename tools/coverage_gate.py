#!/usr/bin/env python3
"""Coverage gate: enforce a minimum line-coverage percentage.

Usage:
  gcovr --json-summary build/coverage.json -r . --exclude 'third_party/'
  python tools/coverage_gate.py build/coverage.json --min 35

The floor starts at the measured baseline; ratchet it upward toward the
roadmap target (>95%) as tests grow. Exit 0 = pass, 1 = below floor.
"""
import argparse
import json
import sys


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("summary_json")
    ap.add_argument("--min", type=float, default=30.0)
    a = ap.parse_args()

    with open(a.summary_json, "r", encoding="utf-8") as f:
        data = json.load(f)

    # gcovr --json-summary shape: {line_total, line_covered, line_percent}
    total = float(data.get("line_total", 0))
    covered = float(data.get("line_covered", 0))
    pct = (100.0 * covered / total) if total > 0 else 0.0
    print(f"coverage: {covered:.0f}/{total:.0f} lines = {pct:.2f}% "
          f"(floor {a.min:.1f}%)")
    if pct + 1e-9 < a.min:
        print("COVERAGE GATE FAILED")
        return 1
    print("COVERAGE GATE PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())