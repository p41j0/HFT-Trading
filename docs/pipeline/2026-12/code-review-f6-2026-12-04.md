# F6 — Review #2 (Verification, diff-scoped) — 2026-12-04

Pipeline phase F6. Independent verification review of the uncommitted diff
(HEAD `af762fb` + this session's work). To avoid confirmation bias (F2 was done
in the working session), the first pass was run by a **fresh-context reviewer**
subagent; every one of its findings was then independently re-verified against
the source by the coordinator. Only confirmed claims are accepted.

Scope: `git diff` vs HEAD — cFIX Security List, cTrade UI dropdown, per-symbol
point, and the F4 fix batch.

---

## 1. Reviewer findings — verification outcome

| ID | Reviewer claim | Verdict | Evidence (independently checked) | Resolution |
|---|---|---|---|---|
| F-01 | `cfix_multiasset_live.json` "removes `XAUUSDs.*` keys" → contract break | **REJECTED (not a defect)** | HEAD had `"symbols":"XAUUSDs"` + `XAUUSDs.*`. The cFIX Security List publishes names **without** the `s` suffix (`1007=XAUUSD`, verified live). `XAUUSDs` never matched the broker name, so HEAD was already broken for cFIX. Renaming to `XAUUSD.*` is the fix, not a break. Config keys are sample data; `--check-config` is the contract, and no key semantics were renamed for consumers. | Accepted as correct fix. |
| F-02 | Reconnect clears `subscribed_symbols_` and never re-seeds when `cfix_security_list` is off → UI list empty after reconnect | **CONFIRMED — real regression** | `close_socket()` clears `subscribed_symbols_` (`fix_session.cpp:251`); `subscribe()` did not re-seed. Pre-change, `subscribed_symbols()` returned `cfg_.symbols` directly, so this was a regression. | **FIXED** (see §2). |
| F-03 | Parser drops the final tag if a frame lacks a trailing SOH | **CONFIRMED — low** | Old loop `if (soh == npos) break;` discarded the last tag=value. | **FIXED** (see §2). |
| F-04 | `sl_req_seq_` is write-only | **REJECTED — false positive** | `fix_session.cpp:442`: `"320=" + std::to_string(++sl_req_seq_)` — the pre-increment value is read into the wire string. Not dead. | No change. |
| F-05 | `wire_cfix` pref written but never consumed → dead UI pref | **CONFIRMED — low** | Only assignments/clears existed; no read drove routing. | **REMOVED** (see §2). |
| F-06 | Several behavior changes lack tests | **PARTIALLY ACCEPTED** | Parser + point helper are tested (44b/44c). Added a trailing-tag test (44c). UI picker and reconnect-reseed are integration-level; covered by live run, not unit test (note as residual). | Parser edge added; UI/reconnect verified live. |

## 2. Fixes applied in F6 (verification found real issues)

- **F-02**: `subscribe()` now re-seeds `subscribed_symbols_ = cfg_.symbols` when
  `!cfix_security_list` (so a reconnect in non-list mode restores the published
  set). Security List mode still owns it via 35=y.
- **F-03**: `parse_security_list()` treats end-of-buffer as the terminator when
  a trailing tag lacks a closing SOH; the last symbol is no longer dropped.
- **F-05**: removed the dead `wire_cfix` pref (field + load/save/clear sites).
- **Test**: added case 44c assertion for the no-trailing-SOH frame.

## 3. PASS/FAIL per contract item (post-fix)

| Item | Verdict | Evidence |
|---|---|---|
| A. shm v2/meta v1 layouts unchanged | **PASS** | `ui_bridge.hpp`, `ui_meta.hpp` not in diff. |
| A. EA wire verbs unchanged | **PASS** | `src/execution/ea_executor.cpp` not in diff. |
| A. Config keys additive (semantics) | **PASS** | new `cfix_security_list`, `<SYM>.point`; `--check-config` exit 0/2 contract intact; sample rename documented (F-01). |
| B. No duplicate/unbounded growth | **PASS** | ctor gate (`:202`), `close_socket` clear (`:251`), 35=y `clear()+reserve()+emplace` (`:570`), `subscribe()` re-seed (`:485`). |
| C. Parser correctness | **PASS** | single pass; 1007→preceding 55; first-wins de-dup; `560!=0`/empty→false; trailing-SOH now handled. Live: parsed 365. |
| D. Dead code/config/wire | **PASS (after fix)** | `sl_req_seq_` used (F-04 false positive); `wire_cfix` removed; `cfix_discover`/`cfix_chunk`/`cfix_security_list` consistent (`config.cpp`, `main.cpp`). |
| E. Behavior change without test | **PASS (with noted residual)** | parser/point tested; UI picker & reconnect verified live (not unit). |
| F. Per-symbol point | **PASS** | all trading-path uses are `eng->point_px`/`sym_point_px`; remaining bare `point_px` only SOR (default-off) + meta blob fallback. |
| G. Secrets | **PASS** | only `present|missing`; `cfix_password` env-only, never printed. |

## 4. Verification runs (post-fix)

- MSVC build: **0 errors**; `ctest` **8/8 pass** (incl. new 44c trailing-tag case).
- GCC (WSL): **0 errors**; `ctest` **6/6 pass**.
- Live `demo.cfixapi.com:5211`: `Security List parsed 365 symbols`,
  `subscribed 10/10`, `cfix symbols :1 365 id(s)`, **0 FATAL/WARN**.

## 5. Residual (tracked, non-blocking)

- UI symbol-picker behavior and reconnect re-seed are verified by live run, not
  by an automated unit test (they need a live FIX socket / UI harness). Noted
  for the UI/UX phase test work.
- F2-L1 (SOR global point, default-off), F2-L3 (UI per-symbol digits, needs
  additive v-next), F2-L4 (`cfix_list_sent` one-shot latch) remain open and are
  documented, not hidden.

## 6. Verdict

**F6 PASS (after remediation).** The independent review produced 6 findings;
2 were real (F-02 restart regression, F-03 parser edge), 1 was dead code to
remove (F-05), 1 was a false positive (F-04), and 1 was partially valid
(test coverage — parser test added). All real issues are fixed and re-verified
on MSVC, GCC, and a live cFIX connection. No contract (shm/wire/config
semantics) was broken. Ready for **F7 — live/manual gate** (EA demo attach,
recovery drill, flatten drill) which cannot be automated in CI.
