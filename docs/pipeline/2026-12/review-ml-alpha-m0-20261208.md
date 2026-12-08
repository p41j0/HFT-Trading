# S-B — Review: ML-alpha M0 online-learning batch (2026-12-08)

Read-only review. No source file changed. Scope is deliberately narrow: the
**only uncommitted, money-adjacent code** in the baseline is the ML-alpha M0
batch (HEAD `48d9dd2` + dirty tree, see `baseline-20261208.md` §1). Earlier
cFIX/UI/per-symbol code was already reviewed (F2/F6), so it is out of scope.

Focus: correctness of the "update the model from the REAL entry feature vector"
claim, label math, metric/observability fallout, venue portability of the
`position_id` key, fail-closed behavior, testability.

Files: `src/main.cpp` (3817-3830, 7200-7298), `include/hft/ml_strategy.hpp`,
`src/strategy/ml_strategy.cpp`, `apps/backtest/main.cpp`.

Lifecycle note: the whole order/report path (`poll_report` → `keeper.on_report`
→ ML capture → ML update, `src/main.cpp:6866-7298`) and `strat->on_tick`
(`:8779`) run on **one thread** (the single `while(true)` at `:5755`; the only
`std::thread` is the feed poller at `:4400`). So `last_features_` is not a data
race — findings below are logic, not threading.

## 1. Findings

| ID | Sev | file:line | Bukti | Dampak | Usul perbaikan |
|---|---|---|---|---|---|
| ML-01 | **H** | `src/main.cpp:7204-7229` vs `:7232-7268` | The capture block fires on *any* `FILLED/PARTIAL_FILL` with `position_id != 0` and only checks `stg_type=="ml_alpha"`, never entry-vs-close. A **close** deal on MT5 reports the *same* `DEAL_POSITION_ID` as the entry (`connectors/mt5/MqlTradeExecutor.mq5:833,846`), and the close order is bound to the engine (`bind_order` at `:5227`), so `order_owner_` resolves `eng`. Processing a close report therefore **overwrites** `ml_entries[position_id]` (`:7218`) with `ml_stg->features()` — the *current/exit-time* vector — in the same iteration, **before** the update block reads it (`:7254`). The update then runs on exit-time features, not entry features. | The M0 headline ("update from the REAL **entry** feature vector") **does not hold live**: the true entry vector captured at entry fill is clobbered by the close fill, and SGD trains on the wrong vector. Silent — no log distinguishes it. Also breaks the "exact match by position_id" guarantee the comment promises. | Capture only on **entry** fills: gate the block with `!order_is_exit[rep->client_order_id]` (map already exists, `:4426/5160`, currently written-never-read) or with `otype_label=="buy-open"/"sell-open"`. Do not key the capture on a bare position id that both legs share. |
| ML-02 | **M** | `src/strategy/ml_strategy.cpp:159-171` | `label` is ±1 (`src/main.cpp:7259-7260`) but `pred` is the raw score `w·x+b` in **price-point** units: features are `(mid-mean)/point_px` etc. (`ml_strategy.cpp:107-115`), magnitudes of tens of points. `error = label - pred` (`:169`) therefore punishes a *correct* large score (score 20, label +1 → error −19) and drives every score toward ±1, shrinking `w`. | The gradient has the right **sign** but the wrong **magnitude/scale**; with `lr=1e-5` and `x` in the tens, a single step can move weights by ~1e-2 (large vs typical weights). Online learning can degrade a working model instead of refining it — a money-path stability risk on `ml_alpha` configs (`ab_live_cfix.json`, `mvp_config.json`). | Put label and prediction on the same scale: learn on `tanh(pred)` (label ±1) or normalize the score before the step, or use the M1 gap-convergence target that is already in score units. Add a clamp and a unit test that a correct prediction yields ~0 update. |
| ML-03 | **M** | `src/main.cpp:7204-7229`, `ml_strategy.hpp:82`, `ml_strategy.cpp:115` | `features()` returns `last_features_`, which is recomputed on **every tick** (`evaluate()`). The capture runs at *fill-report* time, not at signal time. For a market order the fill can arrive several ticks after the score that triggered the trade. | The stored "entry" vector is really "features when the fill report was handled", which need not be the vector that produced the signal/score. Learning then credits/blames features the strategy never acted on (look-ahead-ish drift), weakening the alpha. | Snapshot the feature vector+score **when the signal is emitted** (`poll_signal`/send path) keyed by the order id, and carry that into the fill record; or store per-order at send time. Document the semantics. |
| ML-04 | **M** | `metrics.hpp:44`, `metrics.cpp:154-155`, `src/main.cpp:7263` | HEAD set `ml_online_updates_pending=1` on update and reset to 0 after consume (`git show HEAD:src/main.cpp:7255,7301`). The new code removed **both** the set and the reset; grep finds no remaining writer. The gauge is only `store(0)` at `metrics.hpp:100`. | `hft_ml_online_updates_pending` is permanently 0 — an observability regression. Any dashboard/alert keyed on "pending ML update" silently shows "no learning". `ml_online_updates_total` still increments, so the two disagree. | Either drop the pending gauge (and its metric help text) or set it where updates now happen. Do not leave a contract-shaped metric that can never be true. |
| ML-05 | **M** | `src/main.cpp:7206,7218`, `src/execution/fix_order_session.cpp:122,149`, `include/hft/execution.hpp:104` | Correctness depends on every venue reporting a **stable `position_id` on the entry fill**. Proven only for MT5 (`DEAL_POSITION_ID` on the entry deal). cFIX maps tag `721` into `position_id`, but `execution.hpp:84` documents `721=` as "close this position"; whether an entry fill carries a non-zero `721` is not enforced by code. If an entry fill reports `position_id=0`, the capture block is skipped (`:7206`) and that trade is **never learned from** — silently. | Feature is venue-dependent: works on the MT5/EA path, may be a no-op on cFIX (and MT4 sync). Same config, different learning behavior by venue; no signal to the operator. | Assert/verify per venue: if entry `position_id==0`, key the entry by `client_order_id` and resolve the position id from the close report (or log a one-time "ML: entry has no position id, learning disabled for <venue>"). Add a backtest/unit fixture per venue. |
| ML-06 | **M** | `tests/test_core.cpp:2061-2068` (only ML case), `ml_strategy.hpp:74,82` | No test exercises `update_with_label()`, `features()`, or the capture→update wiring. Case 25 only loads `MlModel` and checks `MlAlphaStrategy` scoring. | A model-mutation path with money impact is untested: ML-01/ML-02 would not be caught by CI. Violates the testability rule for a hot, mutation-bearing path. | Add a `CHECK()` suite: (a) `update_with_label` moves `w` toward a separable label and a correct prediction is a near-no-op; (b) capture stores entry features and a synthetic close does not overwrite them; (c) empty model/features is a no-op. |
| ML-07 | L | `src/strategy/ml_strategy.cpp:147-157` | `update_from_feedback(realized_pnl, predicted_return)` now has **no caller** (grep: declaration + definition only). | Dead public API with stale "scale factor 1000" math that contradicts the new label path; a trap for the next editor choosing between the two. | Remove it, or route it through `update_with_label` so there is exactly one update entry point. |
| ML-08 | L | `src/main.cpp:4421,5095,8156` | `order_owner_` is erased **only** on watchdog no-fill (`:8156`); a normal fill never erases it. Pre-existing, but ML-01's lookup now depends on it. Likewise `order_is_exit` (`:4426/5160`) is written and never read/erased. | Unbounded growth of `order_owner_` over a long session (one `SymbolEngine*` per order forever) and a stale-but-valid mapping the ML capture relies on; `order_is_exit` is the exact fix for ML-01 yet is unused. | Erase `order_owner_`/`order_is_exit` on terminal report (alongside `order_ref`/`order_side` at `:6977-6980`), and use `order_is_exit` to gate the ML capture. |
| ML-09 | L | `src/main.cpp:7263-7264` | `ml_online_updates_total` is incremented even when `update_with_label` early-returns (`x.empty()` / `w.empty()` → `:161`). | Metric can count "updates" that mutated nothing, inflating the learning gauge. | Increment only when the update actually applied (return bool from `update_with_label`). |
| ML-10 | L | `src/main.cpp:3821,7218,7254,7266` | `ml_entries` is erased only on the full-close path (`:7266`). A ticket closed without that path (broker-side SL/TP, sentinel "ticket gone") leaves its entry forever. | Slow unbounded growth keyed by position id (small, but a session-lifetime leak) and a stale entry that could mis-match a **reused** ticket id. | Also erase on `close_orders`/ticket-gone and on watchdog reconcile; or bound the map (LRU/cap). |
| ML-11 | L | `src/main.cpp:3822,3825` | `entry_pnls`, `engine_entry_pnls` are declared and never used (pre-existing at HEAD `:3818`). | Dead state; noise in a hot function scope. | Remove. Out of this batch's purpose, but cheap while here. |

## 2. What is correct (no finding)

- `keeper.on_report` runs at `:7030` **before** the ML blocks, so `was_open`
  (`:6904`) / `realized_pnl` capture the pre-close truth and `!keeper.open()`
  correctly detects the flat transition. `pnl_delta` is the realized delta of
  this cycle.
- Keying on `position_id` (MT5) is a genuine improvement over HEAD's
  `order_id` scan that `break`ed on the first unrelated prediction
  (`git show HEAD:src/main.cpp:7238-7245`) — the *intent* of M0 is right; the
  execution has ML-01.
- The old "consume_updates → assign one model to **every** ML engine"
  broadcast (HEAD `:7294-7304`) is gone; per-strategy update is the correct
  shape (no cross-symbol weight bleed).
- Build is clean, 8/8 ctest pass (S-A); this review changes no code, so the
  gate still holds.

## 3. Verdict

The M0 **direction** is correct (real features, per-position match,
per-strategy update) but the block as written **does not deliver its stated
behavior live**: ML-01 cancels the "entry features" guarantee, and ML-02 can
destabilize the model. These are not build/test failures, so CI is green while
the feature is wrong. Both are small, local fixes in `src/main.cpp:7204-7229`
and `src/strategy/ml_strategy.cpp:159-171` plus a test — good S-C/S-D
candidates. ML-04..ML-06 are cheap hardening; ML-07..ML-11 are cleanup.

Nothing here touches a frozen contract (no shm/wire/config-key/journal change),
so a fix batch can be additive and low-risk.
