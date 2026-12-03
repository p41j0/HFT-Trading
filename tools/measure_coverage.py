#!/usr/bin/env python3
"""Measure aggregate line coverage from a gcov-instrumented build.

Exists so the CI coverage floor is a measured number, not a guess. Walks every
.gcda under the build tree and runs `gcov -n` from the build root (the .gcno
and the source paths are resolved relative to it). Per-file line counts are
summed once per source file. third_party/, tests/ and toolchain headers are
excluded, matching the intent of the CI gcovr --exclude filters.

Usage:
  python3 tools/measure_coverage.py build_cov [--json out.json]
"""
import argparse
import glob
import json
import os
import re
import subprocess
import sys

FILE_RE = re.compile(
    r"File '([^']+)'\s*\nLines executed:([0-9.]+)% of (\d+)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("build_dir")
    ap.add_argument("--json")
    ap.add_argument("--exclude", action="append", default=[])
    a = ap.parse_args()
    excludes = a.exclude or [
        "third_party", "/tests/", "/usr/include", "/usr/lib",
    ]

    build = os.path.abspath(a.build_dir)
    seen = set()
    total = covered = 0
    files = []
    for da in glob.glob(os.path.join(build, "**", "*.gcda"), recursive=True):
        # CMake names the object after the source (anchor.cpp.gcno/.gcda), so
        # gcov needs the directory plus that stem, not a path-less basename.
        name = os.path.basename(da)          # e.g. anchor.cpp.gcda
        d = os.path.dirname(da)
        try:
            # -p preserves the source path in the report; without it gcov
            # prints a bare filename and two same-named sources collide.
            r = subprocess.run(["gcov", "-n", "-p", "-o", d, name],
                               cwd=build, capture_output=True, text=True)
        except FileNotFoundError:
            print("gcov not found", file=sys.stderr)
            return 2
        if r.returncode != 0:
            continue
        for m in FILE_RE.finditer(r.stdout):
            path, pct, n = m.group(1), float(m.group(2)), int(m.group(3))
            if any(x in path for x in excludes):
                continue
            if not path.endswith(".cpp"):
                continue
            key = os.path.normpath(path)
            if key in seen:
                continue
            seen.add(key)
            total += n
            covered += round(n * pct / 100.0)
            files.append({"file": key, "pct": pct, "lines": n})

    pct_all = (100.0 * covered / total) if total else 0.0
    print(f"coverage: {covered}/{total} lines = {pct_all:.2f}% "
          f"across {len(seen)} files")
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump({"line_total": total, "line_covered": covered,
                       "line_percent": pct_all, "files": files}, f, indent=2)
    return 0 if total > 0 else 3


if __name__ == "__main__":
    sys.exit(main())
