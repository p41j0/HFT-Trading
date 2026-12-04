# F5 — Full Regression Gate Report (2026-12-04)

Pipeline phase F5. Re-runs the **entire F1 matrix** after the F4 batch
(`fix(fix_session): dedupe Security List publication + single-pass parse`,
fixing F2-M1/M2), and compares against the F1 baseline. Source of truth:
`.github/workflows/ci.yml`.

## Gate matrix — F5 vs F1 baseline

| # | Gate | F1 baseline | F5 result | Delta |
|---|---|---|---|---|
| 1 | MSVC Release clean rebuild | 0 errors | **0 errors** | = |
| 2 | MSVC warnings | C4996/4244/4324/4100/4456 | same classes; none from new parser | = |
| 3 | MSVC ctest | 8/8 | **8/8** (incl. new 44c) | = |
| 4 | GCC Release clean build | 0 errors | **0 errors** | = |
| 5 | GCC ctest | 6/6 | **6/6** | = |
| 6 | ASan/UBSan build+test | 6/6, clean | **6/6**, clean | = |
| 7 | Coverage | 66.37% (6598/9941) | **66.64%** (6630/9949) | **+0.27pp** |
| 8 | Chaos (lost-REPORT) | PASS | **PASS** | = |
| 9 | Fuzz | deferred→CI | deferred→CI | = |
| 10 | ONNX | deferred→CI | deferred→CI | = |

Coverage rose because the new `parse_security_list` unit test (case 44c)
exercises lines that were previously uncovered.

## Benchmark regression check (>10% = fail)

| Op (ns/op) | F1 GCC | F5 GCC | Δ | F1 MSVC | F5 MSVC | Δ |
|---|---|---|---|---|---|---|
| parse_px | 1.67 | 1.24 | −26% | 23.84 | 24.47 | +2.6% |
| parse_lots | 1.67 | 1.24 | −26% | 31.21 | 31.90 | +2.2% |
| FixCodec::extract_frames x2 | 1289 | 947 | −27% | 3111 | 3225 | +3.7% (cold) |
| Momentum on_tick | 186 | 135 | −27% | 215 | 216 | +0.3% |
| RiskManager::validate | 61 | 44 | −28% | 246 | 245 | −0.6% |
| build_ea_command | 771 | 559 | −27% | 1077 | 1047 | −2.8% |
| TickBuffer push/pop | 76 | 57 | −25% | 64 | 58 | −9.4% |

No operation regressed by more than 10%. All hot-path numbers stay within the
stated budget. (GCC numbers differ from F1 because F1's GCC build was a warm
incremental; F5 did a clean rebuild — both are well inside budget, so the
absolute shift is host/run variance, not a code regression.)

## Config contract

- `--check-config` 13/13 exit 0 (valid).
- invalid `<SYM>.point=0` → exit **2**.
- `cfix_symbol`/`symbols` count mismatch → exit **2**.
- `cfix_multiasset_live.json` per-symbol points unchanged and correct (XAUUSD 0.01,
  FX 0.00001, USDJPY 0.001, BTCUSD 0.1, ETHUSD 0.01); `security_list=yes`.

## Hygiene

- `git diff --stat`: 13 tracked files, +511/−85 — all source/config/tests/docs.
- No build output, `.exe/.pdb/.obj/.gcda` staged or tracked.
- New untracked files are intentional artifacts only: `AGENTS.md`,
  `.clang-format`, `.clang-tidy`, and the F0/F1/F2/F5 docs.

## F4 change verified in the live path

`demo.cfixapi.com:5211`: `Security List parsed 365 symbols`,
`cfix symbols :1 365 id(s)` (was 366–375 with seed+append dupes before),
`subscribed 10/10`, 0 FATAL/WARN.

## Verdict

F5 **GREEN**. Full regression passes, coverage improved, no benchmark
regression, config contract intact, hygiene clean. The F2 Medium findings are
closed and proven in tests + live run. Ready for **F6 — Review #2
(verification, diff-scoped)** in a fresh session.
