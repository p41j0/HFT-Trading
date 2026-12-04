# F2 — Review #1 (Discovery) — 2026-12-04

Pipeline phase F2. Read-only discovery review. Scope: this session's working-tree
changes (cFIX Security List, cTrade dropdown, per-symbol point) **plus** the
touched money/recovery/hot-path regions. Format follows the accepted template
`docs/code-review-2026-11-24.md`. This phase must be a **different session** from
F6 (verification) to avoid confirmation bias.

Severity: **H** exposure/security bypass, **M** wrong controlled behavior / data
loss / operational risk, **L** quality/perf/readability.

Baseline: F0 (`HEAD af762fb` + this session's edits), F1 gates green.

---

## 1. Findings

### 1.1 High

None. No exposure/security bypass introduced. Money-path invariants from the
2026-11-24 review remain intact (see §2).

### 1.2 Medium

| ID | Finding | Location | Evidence | Impact | Proposed fix |
|---|---|---|---|---|---|
| F2-M1 | **`subscribed_symbols_` duplicates and grows without bound.** The constructor seeds it from `cfg_.symbols`, then the 35=y Security List handler **appends** every parsed id on top, and it is never cleared on reconnect (`close_socket` clears `books_` but not this). | `src/market_data/fix_session.cpp:148` (seed), `:544` (append), `:182-197` (no reset) | Seed line `subscribed_symbols_ = cfg_.symbols;` then `subscribed_symbols_.push_back({current_id, val});` per entry; `close_socket` does not touch it | `cfix_quote_session->subscribed_symbols()` (read at `src/main.cpp:6251`) republishes to the UI symbol blob, so the cFIX symbol picker shows **duplicates** and the list **doubles on every reconnect**. Cosmetic in `cfix` trading mode (subscribe() still uses `cfg_.symbols`), but in **discovery** mode the published wire-id list is corrupted. | Clear the vector at the top of the 35=y parse (`subscribed_symbols_.clear();`) before rebuilding it from the Security List, and also reset it in `close_socket`. Do **not** pre-seed in the ctor when `cfix_security_list` is on. |
| F2-M2 | **35=y parse does two full O(n) passes over the frame**, and the first pass has a dead `else if (tag == "55")` branch that does nothing. | `src/market_data/fix_session.cpp:507-523` | First loop matches `55` into an empty body `{ /* comment */ }`; a second loop re-scans for 55/1007/1008 | Wasted work per Security List frame (mild); dead code invites future confusion. Not a correctness bug (results are gated on `560==0 && 146>0`). | Single-pass parse: track `current_id` and handle 55/1007/1008 inline while reading 320/322/560/146. Remove the dead branch. |

### 1.3 Low

| ID | Finding | Location | Evidence | Impact | Proposed fix |
|---|---|---|---|---|---|
| F2-L1 | **SOR split-tolerance still uses the global `point_px`.** A mixed-asset config that enables SOR would compute split tolerance with the first symbol's scale. | `src/main.cpp:4058` | `sor_cfg.split_tolerance_points = ... * point_px;` uses the pre-per-symbol global | Dormant: `sor_enabled=false` and `sor_split_tolerance_points=0` by default. Latent multi-asset bug if enabled. | Make SOR tolerance per-engine (use `eng->point_px`) or document that SOR requires a homogeneous-point config. Track for F3/F4. |
| F2-L2 | **`dynamic_cast` on every engine, every tick, in the exit path.** | `src/main.cpp:8042`, `:8104` | `dynamic_cast<MomentumArbitrageStrategy*>(eng->strat.get())` inside the per-tick/per-position loop | Measured `on_tick` 186 ns is fine, but this is repeated per tick with a position; pre-existing. | Cache a `StrategyKind` enum on `SymbolEngine` at construction; branch on it instead of RTTI. Perf-only; not urgent. |
| F2-L3 | **UI per-symbol digits not representable.** `UiMetaBlob`/`UiSymbolsBlob` (frozen v1) carry one `point_px`/`price_digits`; meta now shows the first engine's scale. | `src/main.cpp:4147-4151`, `include/hft/ui_meta.hpp:81` | `meta_point_px = engines.front()->point_px;` | Multi-asset UI shows one digit scale for all feeds. Known; needs additive v-next. | Defer to the UI/UX phase with an additive `hft_ui_meta_v2` (do not touch v1). |
| F2-L4 | **`cfix_list_sent` is a function-local `static`.** It latches once per process and never re-publishes after a reconnect that changes the symbol set. | `src/main.cpp:6245-6246` | `static bool cfix_list_sent = false;` | If the Security List changes after a reconnect, the UI keeps the first list. Minor (list rarely changes intra-session). | Republish when `subscribed_symbols()` changes (compare a stored hash/count) instead of a one-shot latch. |
| F2-L5 | **35=y `1008=SymbolDigits` ignored.** Digits are derived from `point` config, not from the broker's Security List. | `src/market_data/fix_session.cpp:545-547` | `else if (tag == "1008" ...) { /* could store */ }` | If broker digits differ from config `point`, no cross-check warns. | Optionally store digits and warn on mismatch with `point_px_digits(sym_point_px)`. Cross-check only; config stays source of truth. |

---

## 2. Money-path / recovery / fail-closed verification (no new defects)

Checked that this session's edits did not regress prior H-fixes:

- **TCA side mapping (H-02) intact**: `order_side[id]` set at send (`main.cpp:4726-4727`),
  read as `osd` at fill (`:6463-6465`); per-trade journal uses `eng->point_px`
  (correct per symbol). ✔
- **Exactness intact**: prices `Px` (1e-8), lots `Lots` (1e-2) — no float in the
  order qty/price path; `PositionKeeper::floating_points` uses `point_px_`
  which is now set per-engine (`set_point_px(sym_point_px)`). ✔
- **Recovery fail-closed intact**: `entries stay gated` on unmappable snapshot
  (`main.cpp:7713`), `watchdog orphan revert` (`:7569`), `RECOVERY cannot map
  ticket` (`:7601`) all still present. ✔
- **Per-symbol point resolution**: `resolve_symbol_point_px()` rejects
  <=0/>1/NaN (tested in F0/F1 core suite); config-built and preset-clone paths
  both set `point_px` + `price_digits` + `keeper.set_point_px`. ✔
- **Secrets**: `--check-config` prints only `password present|missing`
  (`main.cpp:2296`); passwords env-only (`:1416-1417`); no secret in logs. ✔
- **Contract**: no shm v2/v1 layout change; `wire_cfix` is a new UI prefs key
  (additive, not a frozen blob); `cfix_security_list` is a new config key
  (additive). EA wire untouched. ✔ (Details in F0 report.)

---

## 3. Testability observation

- `src/main.cpp` remains very large (~8.9k lines) with the tick loop, exit
  logic, SOR, algo slicing, watchdog, and recovery inline. The per-symbol point
  resolution was extracted to `hft::resolve_symbol_point_px()` /
  `point_px_digits()` (testable, good). The F2-M1 parser bug is in
  `fix_session.cpp` and is **unit-testable** if the 35=y parser is factored into
  a free function `parse_security_list(frame, &map, &list)` — recommended in F4.

---

## 4. Verdict

- **0 High, 2 Medium, 5 Low.** The two Medium findings are both in the cFIX
  Security List code added this session and are contained to the UI/discovery
  symbol list and parsing efficiency — **not** the order/risk path.
- Both Medium findings are cheap to fix and should be batched together as the
  first **F4** change (one commit: "fix(fix_session): dedupe Security List
  symbol publication + single-pass parse"), with a new `CHECK()`-based unit test
  for the parser.
- Lows are tracked; F2-L1 (SOR global point) should be folded into the F3/F4
  plan if SOR is ever enabled for multi-asset.

Ready for **F3 — Architect** decision gate: is there structural work needed?
Per the pipeline trigger rules, the Mediums are single-function fixes (not
structural), and the listed lows are localized. **No architectural refactor is
required**; proceed straight to F4 for the two Medium fixes, then F5.

---

## 5. F4 remediation (same day)

Batch: `fix(fix_session): dedupe Security List publication + single-pass parse`.

- **F2-M1 fixed**: added `subscribed_symbols_.clear()` at the top of the 35=y
  rebuild, reset in `close_socket()`, and stopped seeding from `cfg_.symbols`
  in the ctor when `cfix_security_list` is on. The list is now rebuilt from the
  Security List only.
- **F2-M2 fixed**: extracted a single-pass `hft::parse_security_list(frame,
  &out)` free function (`include/hft/fix_session.hpp`, `fix_session.cpp`);
  de-duplicates by SecurityID (first wins), gates on `560==0`. The 35=y handler
  now calls it and no longer re-scans the frame.
- **New test**: `tests/test_core.cpp` case 44c covers id→name, duplicate
  collapse, and the `560!=0` reject path.

Verification (F4):
- MSVC build 0 errors; `ctest` **8/8 pass** (incl. 44c).
- GCC (WSL) build 0 errors; `ctest` **6/6 pass**.
- Live `demo.cfixapi.com:5211`: `Security List parsed 365 symbols`,
  `cfix symbols :1 365 id(s)` (previously 366–375 due to seed+append dupes),
  `subscribed 10/10`, **0 FATAL/WARN**.

F2-L1..L5 remain tracked for F5/F6 and the UI phase.
