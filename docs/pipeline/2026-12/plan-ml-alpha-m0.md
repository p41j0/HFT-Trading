# S-C — Refactor plan: ML-alpha M0 online learning (2026-12-08)

Input: `docs/pipeline/2026-12/review-ml-alpha-m0-20261208.md` (findings ML-01 ..
ML-11). Pipeline: S-A green baseline → S-B review → **this plan** → S-D one
batch per session.

Guiding constraints (`AGENTS.md`):
- One batch = one purpose = one commit; build + relevant suite after each.
- No frozen-contract change. **Important:** `ml_updates`/`ml_promotions`/
  `ml_checkpoints` live in the **FROZEN** `hft_ui_bridge_v2` `UiSnapshot`
  (`include/hft/ui_bridge.hpp:77`, magic HUI2 v2). We must **keep** that field
  fed; only the separate Prometheus gauge `hft_ml_online_updates_pending` is
  dead. Never reorder/shrink `UiSnapshot`.
- No `third_party/**`, `assets/**`, build output.
- The ML path runs on the single loop thread (tick + report handling share
  `while(true)` at `src/main.cpp:5755`), so batches below are logic fixes, not
  concurrency work.

## 0. Shape of the fix (why these batches)

The M0 batch is conceptually: "on entry fill, remember the feature vector; on
close, take one SGD step toward the realized outcome." That is the right shape.
The defects are that (a) the *entry* capture also fires on the *close* fill,
(b) it captures *fill-time* features instead of *signal-time* features, (c) the
label is not on the same numeric scale as the score, and (d) observability/tests
followed the old code path and rotted.

So the target design is a small, explicit **entry-feature tracker** with one
write point and one read point:

```
signal emitted   -> snapshot(score, features) keyed by client_order_id  (send time)
entry fill       -> move client_order_id record -> ml_entries[position_id]
close fill       -> read ml_entries[position_id]; one SGD step; erase
guard            -> only entry fills create records; close fills never do
```

Batches 1–3 converge on that design incrementally so each is independently
shippable and revertable. Batches 4–6 are observability/test; batch 7 is
cleanup.

## 1. Local fix vs Agent Architect

| Concern | Class | Note |
|---|---|---|
| ML-01 capture gating, ML-02 label scale, ML-04 gauge, ML-07/09/10/11 cleanup | **Local fix** | Small edits in `src/main.cpp:7200-7298`, `src/strategy/ml_strategy.cpp`. No structural change. |
| ML-03 signal-time snapshot, ML-05 venue fallback | **Local fix, medium** | Touches the entry/done path but not the wire or shm contract. |
| ML-06 tests | **Local fix** | New `CHECK()` cases in `tests/test_core.cpp`. |
| `src/main.cpp` is a 9.6k-line god-file holding ML state next to execution/risk | **Agent Architect (defer)** | A proper `MlEntryTracker` unit (own type, unit-testable, extracted from `main`) would remove the "map + printf + counter" scatter. Out of scope for a bug-fix batch; record as a roadmap item, do **not** start it here. |
| No dependency cycles / duplication introduced by these fixes | — | Confirmed: changes stay within main-loop locals + `MlAlphaStrategy`. |

Recommendation: do Batches 1–2 as ordinary fixes now (the two real defects), then
3–6 hardening, then 7 cleanup. The god-file extraction is a separate future
session (Agent Architect), not S-D.

## 2. Batches

Each batch: **compile + run the named suite from repo root**; full `ctest` when
`hft_core` is touched (it always is, via `ml_strategy.cpp`). `--check-config` is
**not** required (no config parsing changes in any batch). Rollback for every
batch = `git revert <that one commit>` (squash-merged, single purpose).

### Batch 1 — Gate ML capture to ENTRY fills only (ML-01) — HIGH

- **File:** `src/main.cpp:7200-7229`.
- **Change:** the capture block currently accepts any `FILLED/PARTIAL_FILL` with
  `position_id != 0`. Use the send-time entry/exit label already captured as
  `otype_label` (`src/main.cpp:6925-6927`, "authoritative side+entry/exit from
  send time") and require an entry: `otype_label` is `"buy-open"`/`"sell-open"`
  (`:5161-5165`). Add `&& std::strstr(otype_label, "-open")` (or an equivalent
  explicit check) to the capture condition. Do **not** touch the update block
  (`:7253-7268`).
- **Scope proof (verified):** the capture block (`:7204`) is inside the
  `if (eng)` block that opens at `:6901` and closes at `:7294`; `otype_label`
  is declared at `:6926` in that same scope, so it is usable at `:7204`. It is
  copied from `order_type` (`std::unordered_map<uint64_t, const char*>`,
  `:4429`) whose values are **string literals** (`:5161-5165`), so the `const
  char*` stays valid even after `order_type.erase()` at `:6979` (literals have
  static storage). No lifetime hazard.
- **Contracts touched:** none (shm v2, EA wire, config keys, journal all
  untouched).
- **Why this is the H fix:** a close deal reports the same MT5 `position_id`
  (`connectors/mt5/MqlTradeExecutor.mq5:833,846`) and is bound to the engine
  (`bind_order` at `:5227`), so the close fill currently overwrites
  `ml_entries[position_id]` with exit-time features before the update reads it.
- **Pass criteria:**
  - Build 0 errors / no new /W4 class.
  - `ctest -R core` pass.
  - Reasoned trace: on a position, `"ML captured entry"` prints **once** (on
    the entry fill) and **not** again on the close fill.
- **Rollback:** revert Batch 1 commit; capture reverts to current (buggy) state,
  nothing else depends on it.

### Batch 2 — Put label and prediction on one scale; count only real updates (ML-02, ML-09) — MEDIUM

- **Files:** `src/strategy/ml_strategy.cpp:159-171`,
  `include/hft/ml_strategy.hpp:74`, `src/main.cpp:7259-7265`.
- **Change:**
  - `update_with_label(...)` → `bool update_with_label(...)`: return `false` on
    the `x.empty() || w.empty()` no-op, `true` when a step applied.
  - Fix the scale mismatch: `pred` is a raw point-scale score (features are
    `Δ/point_px`, magnitudes ~tens) while `label` is ±1. Learn in a bounded
    space: compute `p = tanh(pred)` (or normalize by `|x|` before the dot) and
    `error = label - p`, leaving `model_.update` semantics intact. Optionally
    clamp `error` to `[-2, 2]`.
  - In `src/main.cpp`, increment `ml_online_updates_total` only when
    `update_with_label` returns `true`.
- **Contracts touched:** none frozen. `ml_updates` (frozen `UiSnapshot`) still
  derives from `ml_online_updates_total` (`src/main.cpp:4675`) and stays valid.
- **Pass criteria:**
  - Build 0 errors; `ctest -R core` pass.
  - New sanity (can be Batch 6's test, but assert here): a feature/label pair
    the model already predicts correctly (e.g. score ~ +1) yields a
    near-zero weight change; a clearly-wrong pair moves weights in the right
    direction.
- **Rollback:** revert Batch 2 commit; `update_with_label` reverts to `void` and
  the old unscaled error. Batch 1 is independent.

### Batch 3 — Snapshot features at SIGNAL time, not fill time (ML-03) — MEDIUM

- **Files:** `src/main.cpp` (signal path `:8781` region; report path `:7204`).
- **Change:** when `poll_signal()` returns a signal for an `ml_alpha` engine,
  capture `(last_score, features)` immediately (the strategy exposes both) into
  a small map keyed by the **client_order_id** assigned on send
  (`bind_order`/`send_tracked` at `:9477-9482`). On the entry fill, move that
  record into `ml_entries[position_id]` instead of reading `features()` at
  report time. Erase the pending client_order_id record on terminal report.
  - This removes the "features are whatever the tick was at fill handling"
    drift and is compatible with Batch 1 (capture still only on entry).
- **Contracts touched:** none.
- **Pass criteria:** build; `ctest -R core`; trace: captured vector equals the
  vector at signal time (log both once and compare), not a later tick.
- **Rollback:** revert; falls back to Batch-1 fill-time capture (still correct
  direction, just less precise). Independent because Batch 1 gates, Batch 3 only
  changes *what vector* is stored.

### Batch 4 — Restore or retire the dead pending gauge (ML-04) — MEDIUM

- **Files:** `include/hft/metrics.hpp:44`, `src/metrics/metrics.cpp:154-155`,
  `src/main.cpp:7263`.
- **Change:** HEAD set `ml_online_updates_pending=1` on update / `0` after
  consume; the M0 batch removed both writers, leaving a permanently-0 gauge.
  Pick one: (a) **retire** — drop the Prometheus gauge + field if nothing reads
  a "pending" flag now that updates apply inline, or (b) **restore semantics** —
  set it where an update is staged and clear when applied. Prefer (a) unless a
  dashboard needs it. **Do not** remove `UiSnapshot::ml_updates` (frozen).
- **Contracts touched:** Prometheus text output only (`metrics.cpp`), not a
  frozen contract. `--check-config` unaffected.
- **Pass criteria:** build; `ctest -R core` (metrics tests, if any); the
  `hft_ml_online_updates_*` series is self-consistent (no gauge that can never
  be non-zero without a documented reason).
- **Rollback:** revert.

### Batch 5 — Venue portability of the entry key (ML-05) — MEDIUM

- **Files:** `src/main.cpp:7204-7229` (+ one-time log), possibly a small venue
  capability note.
- **Change:** MT5 reports `DEAL_POSITION_ID` on the entry deal, so
  `position_id != 0` works. cFIX maps tag `721` (`fix_order_session.cpp:122,149`
  → `execution.hpp:104`) but `721` is documented as "close this position"
  (`execution.hpp:84`); an entry fill may arrive with `position_id == 0`, which
  silently disables learning. Make it explicit: when an `ml_alpha` **entry** fill
  lacks a position id, either (a) fall back to keying by `client_order_id` and
  reconcile at close, or (b) emit a one-time
  `"ML: entry has no position id - learning disabled for <venue>"`. Choose (b)
  as the minimal fail-visible fix; (a) only if cFIX ML is actually intended.
- **Contracts touched:** none.
- **Pass criteria:** build; `ctest -R core`; a cFIX-replay run logs the
  one-time notice instead of silently never learning.
- **Rollback:** revert.

### Batch 6 — Tests for the ML mutation path (ML-06) — MEDIUM

- **File:** `tests/test_core.cpp` (new cases beside case 25 at `:2061`). Use the
  existing `make_tick` helper (`:72`) and `models/eurusd_linear.json`.
- **Change:** add `CHECK()` cases:
  1. `update_with_label` no-op on empty model/features (returns `false`, weights
     unchanged).
  2. A correct prediction → ~zero step; a wrong prediction → weights move in
     the sign of `error`.
  3. `features()` returns the 4-vector the score used; after a new tick it
     changes (documents the semantics Batch 3 relies on).
  4. (if Batch 3 lands) capture stores the signal-time vector and a synthetic
     close does not overwrite it.
- **Pass criteria:** `ctest -R core` pass, new cases green; no change to other
  suite counts (still 8 suites, `core` still a single target).
- **Rollback:** revert tests alone (no product code).

### Batch 7 — Cleanup (ML-07, ML-10, ML-11) — LOW

- **Files:** `src/strategy/ml_strategy.cpp:147-157`, `include/hft/ml_strategy.hpp:70`,
  `src/main.cpp:3822,3825,4421,6977-6980,7266`.
- **Change:** remove the now-unused `update_from_feedback` (ML-07) or route it
  through `update_with_label` (one entry point); remove dead `entry_pnls` /
  `engine_entry_pnls` (ML-11); bound/erase `ml_entries` on non-close terminal
  paths and ticket-gone reconcile (ML-10); optionally erase `order_owner_` /
  `order_is_exit` on terminal report alongside `order_ref`/`order_side` (ML-08).
- **Contracts touched:** none. Keep `UiSnapshot` as-is.
- **Pass criteria:** build; full `ctest` (8/8) from repo root.
- **Rollback:** revert.

## 3. Ordering & dependencies

```
Batch 1 (H, ML-01)  ── independent, ship first
Batch 2 (M, ML-02/09) ── independent
Batch 6 (M, tests)   ── can land with 1/2 (asserts 2); otherwise after 2
Batch 3 (M, ML-03)   ── after 1 (refines capture); 6 case 4 follows it
Batch 4 (M, ML-04)   ── independent
Batch 5 (M, ML-05)   ── after 3 (uses the entry-key path)
Batch 7 (L, cleanup) ── last
```

Minimum to make M0 *true to its claim*: **Batch 1 + Batch 2**. Everything else
is hardening/cleanup. If only one session is spent, do Batch 1.

## 4. Global pass/rollback rules for S-D

- Run from repo root: `cmake --build build_release --config Release` then
  `ctest --test-dir build_release -C Release --output-on-failure`.
- Do **not** run `*_acceptance` suites while the live `hft_mvp` (PID 25380) /
  `hft_ui` (PID 22896) from the prior session are running; use
  `ctest -E acceptance` for interim checks, full `ctest` only when the live
  engine is stopped by the operator (see `baseline-20261208.md` §2).
- One commit per batch; message names the batch and the behavior (e.g.
  `fix(ml): capture entry features only on entry fills (S-D batch 1)`).
- Any batch that changes behavior must state, in the commit body, which finding
  (ML-xx) it closes and the observed before/after.
- Never print secrets; no secret path touched here anyway.

## 5. Residual risk if S-D is deferred

- The uncommitted M0 batch stays dirty in the working tree; the baseline is then
  "HEAD + a known-buggy ML learning path." Either commit M0 (accepting ML-01/
  ML-02) with a tracking note, or land Batch 1 before committing. Recommended:
  land **Batch 1 + Batch 2** then commit the whole ML-alpha work as one
  reviewed change.
