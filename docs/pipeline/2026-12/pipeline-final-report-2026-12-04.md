# Pipeline Final Report — hft-platform (2026-12-04)

Consolidated report for the full 9-phase review/refactor pipeline (F0–F8) and
the live execution verification. Repo: `C:\workspace\hft-platform`, branch
`main`. Source of truth for gates: `.github/workflows/ci.yml` and
`AGENTS.md`.

---

## 0. Executive summary

- **Pipeline F0–F8: complete, all gates green** on the committed tree.
- **Feature scope delivered:** cTrader FIX Security List (35=x/35=y) discovery,
  cTrade UI symbol/account dropdowns, per-symbol price increment (multi-asset
  correctness), and multi-symbol EA execution alias.
- **Live execution proven** on real demo terminals: a standalone round trip plus
  a **four-scenario matrix** (OneLeg cFIX↔MT4, TwoLeg MT5↔MT5, MT4↔MT4,
  MT5↔MT4). All completed OPEN→FILLED→CLOSE and ended **flat**
  (`AUDITEND|…|0|0.00`), no orphan positions.
- **Remaining pre-merge action:** confirm the two CI-only gates (libFuzzer
  fuzz, ONNX backend) are green in CI. Everything runnable locally is green.
- **Commits:** `e004831`, `4cf9c6d`, `2ab11b1`, `409b882`. Working tree clean.

---

## 1. Phase results

| Phase | Outcome | Evidence / artifact |
|---|---|---|
| F0 Baseline & Contract Freeze | green baseline; contracts frozen | `baseline-f0-2026-12-04.md` |
| F1 Test/Debug matrix | green (fuzz/ONNX deferred to CI) | `f1-gates-2026-12-04.md` |
| F2 Review #1 (discovery) | 0 H, 2 M, 5 L | `code-review-f2-2026-12-04.md` |
| F3 Architect | not required (no structural work) | — |
| F4 Code (fix F2-M1/M2) | dup symbol list + two-pass parse fixed | commit `e004831` |
| F5 Regression | green; coverage 66.6% | `f5-regression-2026-12-04.md` |
| F6 Review #2 (verification) | 2 real fixed, 1 dead code removed, 1 false positive rejected | `code-review-f6-2026-12-04.md` |
| F7 Live/manual | PASS incl. real ORDER cycle | `f7-live-gate-2026-12-04.md` |
| F7 ext. four scenarios | all 4 PASS, all flat | `f7-live-scenarios-2026-12-04.md` |
| F8 Closeout | PASS — release-ready for reviewed scope | `f8-closeout-2026-12-04.md` |

---

## 2. Gate matrix (final, committed tree)

| Gate | Result |
|---|---|
| MSVC Release build | **0 errors** |
| MSVC ctest | **8/8 pass** |
| GCC Release build (WSL) | **0 errors** |
| GCC ctest | **6/6 pass** |
| ASan/UBSan | **6/6 pass**, no report |
| Coverage | **66.6%** (floor 60) |
| Chaos (lost-REPORT) | PASS |
| Benchmark | within budget; no >10% regression |
| `--check-config` | 13/13 exit 0; invalid point / id-count mismatch → exit 2 |
| Fuzz / ONNX | **CI-only** — must be green before merge to main |

Warnings are pre-existing classes (C4996/C4244/C4324/C4100/C4456); none from the
new code.

---

## 3. Delivered changes (feature batch `e004831`)

### cFIX Security List (35=x/35=y)
- Request after logon when `cfix_security_list` is set; parse 35=y into the
  official id→name map via single-pass `hft::parse_security_list()`
  (de-duplicated by SecurityID, gated on `560==0`, resilient to a missing
  trailing SOH). Fixes seed+append duplication and clears on reconnect.

### cTrade UI
- Symbol dropdown shows the **instrument name**, not the FIX SecurityID; the
  FIX id stays in config and drives sorting. Account-profile combo width fixed
  so its chevron is reachable.

### Multi-asset correctness
- Per-symbol `<SYM>.point` overrides the global point; all engine-scoped math
  (spread, gap, TP/SL, PnL points, vol filter, exec offsets) uses
  `eng->point_px`. `resolve_symbol_point_px()` / `point_px_digits()` helpers
  with unit tests. `cfix_multiasset_live.json` carries 10 instruments with broker-true
  points.

### Execution symbol alias
- Apply every `provider.<id>.symbol_map` pair as a canonical→wire EA alias so a
  >1-symbol config maps bare cFIX names (`XAUUSD`) to native MT names
  (`XAUUSDs`, `EURUSD.ecn`) on SPEC/ORDER/AUDIT. Previously only one symbol
  could be aliased → multi-symbol orders rejected as "symbol not found".

### Config contract
- `--check-config` now fails (exit 2) on non-positive `<SYM>.point` and on a
  `cfix_symbol`/`symbols` count mismatch (index alignment enforced).

### Tooling / docs
- `AGENTS.md`, `.clang-format`, `.clang-tidy`,
  `CMAKE_EXPORT_COMPILE_COMMANDS`, F0–F8 reports, live drill configs.
- `test-engineer` agent permission extended to write `tests/**` + `CMakeLists.txt`.

---

## 4. Contract integrity (unchanged)

- shm `hft_ui_bridge_v2` (HUI2/v2) and `hft_ui_meta_v1` (UIM1/v1): **untouched**.
  Additive blobs (v3, trades v1, symbols v1, schedule) untouched.
- EA wire verbs: **untouched** (no MQL recompile needed; binaries current).
- Config JSON: additive keys only; `--check-config` 0/2 contract preserved.

---

## 5. Live execution verification

Venue map (probed read-only: feeder `35=W` + executor `SPEC`):

| Feeder/Exec | Account | XAUUSD native | digits/point |
|---|---|---|---|
| 20003/21003 | TradeQuo-Demo MT5 | `XAUUSDs` | 2 / 0.01 |
| 20004/21004 | ICMarketsSC-Demo MT5 | `XAUUSD` | 2 / 0.01 |
| 20005/21005 | ICMarketsSC-Demo04 44980411 (FBS MT4) | `XAUUSD` | 2 / 0.01 |
| 20006/21006 | Exness-Trial9 70711965 (Octa MT4) | `XAUUSD` | 3 / 0.001 |

Scenarios (each OPEN→FILLED→CLOSE, then broker AUDIT):

1. **OneLeg cFIX(IC) vs Octa MT4 Exness (3-digit)** — PASS, flat.
2. **TwoLeg MT5 TradeQuo vs MT5 ICMarketsSC** — PASS, flat (A +0.21 / B −0.24).
3. **TwoLeg MT4 Exness vs MT4 ICMarketsSC** — PASS, flat (A +1.15 / B −1.12).
   The engine first refused a same-account attempt (fail-closed guard), then
   traded once two distinct accounts were assigned.
4. **TwoLeg MT5 vs MT4** — PASS, flat, per-leg digits 2dp/3dp.

All executors after the runs: `AUDITEND|…|0|0.00` (no orphan).

---

## 6. Residual-risk register (tracked, non-blocking)

| ID | Risk | Owner action |
|---|---|---|
| R-1 | UI picker & reconnect re-seed verified live, not by unit test | Add UI harness test in UI phase |
| R-2 | `cfix_list_sent` one-shot static; post-reconnect set changes not republished | Revisit if broker list changes intra-session |
| R-3 | SOR split tolerance uses global `point_px` (default-off) | Per-engine point before enabling SOR on mixed assets |
| R-4 | UI per-symbol digits need additive `hft_ui_meta_v2` (v1 frozen) | Plan with UI phase |
| R-5 | `1008=SymbolDigits` ignored (config point is source of truth) | Optional SPEC cross-check warning |
| R-6 | `min_order_spacing_sec` effective value comes from `risk_limits.json` (120 s), not app config | Use `risk_limits.json` to tune spacing |
| R-7 | Fuzz (libFuzzer) and ONNX gates are CI-only | Must be green in CI before merge to main |
| R-8 | TwoLeg gap uses one `point_px` for both legs | For mixed-digit pairs, gap threshold assumes a common scale (Px-level exit worked); document/guard if needed |

---

## 7. Pre-merge checklist

- [x] MSVC build + ctest 8/8
- [x] GCC build + ctest 6/6
- [x] ASan/UBSan clean
- [x] Coverage ≥ 60
- [x] Chaos
- [x] `--check-config` contract (0/2)
- [x] Live demo round trip + four-scenario matrix, all flat
- [ ] CI: fuzz-fix-parser green
- [ ] CI: onnx-backend green

---

## 8. Conclusion

The pipeline is complete and green on everything runnable in this environment.
The reviewed feature set (cFIX Security List, cTrade UI dropdowns, per-symbol
point correctness, multi-symbol execution alias) is implemented, tested, and
verified against live MT4/MT5 demo terminals with flat books. The only open
items are the two CI-only gates (fuzz, ONNX) and the documented residual risks,
none of which blocks the reviewed scope. **Release-ready pending CI
confirmation.**
