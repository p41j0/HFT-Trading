# P0 + P1 — Foundation refactor and per-symbol TP/SL (2026-12-05)

Scope, executed strictly in order with a verification gate between stages:
P1 was not started until P0 passed every gate.

## P0 — behavior-preserving foundation refactor

`StrategyBaseline` was a flat single-symbol value set; it is now a per-symbol
map so a later stage can edit every configured symbol independently.

Changes (`apps/ui/connections_ui.hpp`, `apps/ui/connections_ui.cpp`):

- New `SymbolBaseline` struct holds the per-symbol thresholds.
- `StrategyBaseline` keeps `enabled/loaded/source_config/error/symbol` and adds
  `std::map<std::string, SymbolBaseline> symbols`.
- `baseline_values_ok` validates each entry via `symbol_baseline_ok`.
- `load_strategy_baseline` populates `symbols` (P0: only the selected symbol).
- `write_strategy_override` emits the selected symbol's block (byte-identical
  output to the previous single-symbol writer).
- Draw/launch sites bind to `symbols[symbol]` instead of flat fields; the
  reload gate still keys on config/symbol change.

Observable behavior is unchanged: the override file produced for the selected
symbol carries the same keys/values as before.

### P0 verification

- Build (MSVC Release, `build_release`): `hft_mvp` + `hft_ui` link OK.
- 8 ctest suites: **100% passed (8/8)**.
- `--check-config` on all `config/*.json`: **14/14 exit 0**.
- Multi-symbol override (`XAUUSD/EURUSD/USDJPY` `leg_tp_points`/`leg_sl_points`)
  via `--strategy-override=...` + `--check-config`: **exit 0, `check-config: OK`**.

## P1 — per-symbol TP/SL

The one-leg `tpsl` exit used one global `cfg.tp_points`/`cfg.sl_points`; the
override allow-list did not accept `tp_points`/`sl_points`; the UI only edited
one symbol and only `leg_tp_points`/`leg_sl_points`.

Engine (`src/main.cpp`):

- `SymbolEngine` gains `tp_points`/`sl_points`, resolved per symbol from
  `<SYM>.tp_points`/`<SYM>.sl_points` (default = global `cfg.tp_points`/
  `cfg.sl_points`) with a fatal finite/range (0..1e6) check.
- The `tpsl` exit and `VolumeSpec.stop_points` now use the per-engine values
  instead of the removed globals; no-key configs fall back to the exact prior
  global numbers.
- Override allow-list accepts `tp_points`/`sl_points` with the same 0..1e6
  range guard as the other point fields.
- `--check-config` prints `symbol tpsl: <SYM> tp=.. sl=..` per symbol and
  fails (exit 2) on out-of-range values, making the contract observable.

UI (`apps/ui/connections_ui.{hpp,cpp}`):

- `SymbolBaseline` gains `tp_points`/`sl_points`.
- `load_strategy_baseline` fills **every** configured symbol.
- `write_strategy_override` writes a per-symbol block (incl. `tp_points`/
  `sl_points`) for every configured symbol.
- The baseline panel has a symbol selector and a TP/SL edit row; the reload
  gate only fires on config change, so the edited-symbol selection survives
  redraws.

### P1 verification

- Build (MSVC Release, `build_verify`): all targets incl. `hft_mvp`, `hft_ui`,
  8 test exes link OK.
- 8 ctest suites: **100% passed (8/8)**.
- `--check-config` on all `config/*.json`: **14/14 exit 0**.
- Multi-symbol TP/SL override on `cfix_multiasset_live.json`
  (`XAUUSD 111/222`, `EURUSD 333/444`, `USDJPY 555/666`, `BTCUSD 777/888`):
  **exit 0**; `symbol tpsl` reflects each override and non-overridden `AUDUSD`
  stays at global `150/600`.
- Fallback check: `mvp_config.json` (no global tp/sl keys) prints
  `EURUSD tp=1.00 sl=7.00`, matching `AppConfig` defaults.
- Runtime smoke (`chaos_replay.json`): engine starts, `EURUSD/A` `state=running`,
  no FATAL.

## P2 — surface the remaining allow-listed fields in the UI

The engine already accepted 8 per-symbol numeric overrides the UI could not
write (Masalah 1): `commission_points`, `signal_mode`, `min_hold_sec`,
`random_close_from_sec`, `random_close_to_sec`, `pair_confirm_ms`,
`pair_tp_money`, `pair_sl_money`.

UI (`apps/ui/connections_ui.{hpp,cpp}`):

- `SymbolBaseline` gains the 8 fields (`signal_mode` is `int`, the rest
  `double`); defaults mirror `AppConfig`.
- `symbol_baseline_ok` validates each field against the engine's own bounds so
  the UI never writes a value the engine refuses (`signal_mode` 0/1;
  `commission_points` 0..1e5; seconds 0..86400 with from<=to; `pair_confirm_ms`
  0..600000; pair money 0..1e12).
- `load_strategy_baseline` fills all 8 per symbol from config with global
  fallbacks.
- `write_strategy_override` emits all 8 keys per symbol for every configured
  symbol.
- The editor table gains rows: commission / signal mode, min hold / pair
  confirm, random close from/to, pair TP/SL money.

### P2 verification

- Build (MSVC Release, `build_verify`): `hft_mvp`, `hft_ui` link OK.
- 8 ctest suites: **100% passed (8/8)**.
- `--check-config` on all `config/*.json`: **14/14 exit 0**.
- Multi-symbol override of the new fields on `cfix_multiasset_live.json`
  (`XAUUSD/EURUSD/USDJPY/BTCUSD`): **exit 0, `check-config: OK`**.
- Invalid input rejected with exit 2 and a precise message:
  `signal_mode=2` (must be 0 or 1), `commission_points=-1` (out of range),
  `random_close_from_sec > random_close_to_sec`, `pair_confirm_ms=7000000`
  (out of range), unknown key (`not overrideable`).
- Runtime smoke (`chaos_replay.json`): engine starts, `EURUSD/A`
  `state=running`, no FATAL.

## P3 — widen the allow-list to selected behavior knobs

Five more per-symbol knobs are now overrideable, each wired to real engine
consumption (not accepted-and-ignored):

- `exit_dev_points` and `window`: already read via `<SYM>.` in the engine; added
  to the allow-list with a finite 0..1e6 range guard.
- `pair_slots`: read via `<SYM>.pair_slots`; allow-listed and constrained to an
  integer 1..8 (matching the engine's own fatal check).
- `entry_order_type`: new enum string (market|limit|stop|postonly) in the
  allow-list, validated and quoted as a JSON string in the overlay.
- `entry_limit_offset_points`: new finite 0..1e6 numeric.

Engine wiring (`src/main.cpp`):

- The per-symbol exec-policy loop now seeds `open_type`/`open_offset_points`
  from `<SYM>.entry_order_type`/`<SYM>.entry_limit_offset_points` (falling back
  to global) before applying `<SYM>.exec_open_*`; the preset-rebuild path does
  the same. An invalid resolved `entry_order_type` is fatal.
- `--check-config` prints `symbol exec: <SYM> type=.. off=.. exit_dev=.. win=..
  slots=..` and fails (exit 2) on out-of-range/unknown values.

UI (`apps/ui/connections_ui.{hpp,cpp}`):

- `SymbolBaseline` gains `exit_dev_points`, `window`, `pair_slots`,
  `entry_order_type`, `entry_limit_offset_points`; validated to the same
  bounds, loaded per symbol, written per symbol, and editable (Exit dev,
  Window, Pair slots, Entry limit offset, Entry order type) in the table.

### P3 verification

- Build (MSVC Release, `build_verify`): `hft_mvp`, `hft_ui` link OK.
- 8 ctest suites: **100% passed (8/8)**.
- `--check-config` on all `config/*.json`: **14/14 exit 0**.
- Multi-symbol override on `cfix_multiasset_live.json`: `symbol exec` reflects
  `XAUUSD limit/12.5/exit_dev 9/win 40/slots 3`, `EURUSD market/exit_dev 4/
  win 25/slots 2`, `USDJPY stop/off 7`, `BTCUSD slots 5`; non-overridden
  `AUDUSD` stays default. **exit 0**.
- Invalid input rejected with exit 2: `entry_order_type=bogus`,
  `pair_slots` 0/9/1.5, `exit_dev_points=-1`, `window=-3`,
  `entry_limit_offset_points=-2`.
- Runtime smoke (`chaos_replay.json`): `EURUSD/A state=running`, no FATAL.

## P4 — source badges, overview matrix, restart banner (UI only)

No engine behavior change; presentation and operator safety only.

- `StrategyBaseline` keeps a pristine `loaded_values` snapshot and a
  `max_spread_from_risk` map so the panel can label each field's provenance,
  plus an `applied_fingerprint` of what the last START wrote.
- **Source badge** (`cfg` / `risk` / `override`) appended after Min gap, Max
  spread, Lot, TP, SL; `risk` marks `max_spread_points` that inherited
  `risk_limits.json` (no `<SYM>.max_spread_points`).
- **Overview matrix**: when a config has more than one symbol, a compact table
  lists every symbol with `cfg` / `override` / `invalid` state (invalid in red,
  override in green), its TP/SL, and exit mode — so EURUSD/USDJPY/BTCUSD are
  scannable without opening each editor row.
- **Restart banner**: while the engine is live it states edits apply on the
  next START; otherwise it shows "changes pending" when the current values
  differ from the last applied fingerprint, or "matches the last START".
- `launch_engine` records `applied_fingerprint` after a successful override
  write.

### P4 verification

- Build (MSVC Release, `build_verify`): `hft_ui` links OK.
- 8 ctest suites: **100% passed (8/8)** (no behavior drift).
- `--check-config` on all `config/*.json`: **14/14 exit 0**.
- The badge/matrix/banner are UI-only and have no automated harness; verified by
  compile + no-regression gates. The underlying fingerprints use exact equality
  over every per-symbol field.

## P5 — one allow-list schema (closes M6)

The override allow-list was duplicated in three places (UI struct/validator, UI
writer, engine validator), so a key or bound could drift between what the UI
writes and what the engine accepts.

- New header `include/hft/strategy_override_schema.hpp` holds the single
  `hft::kOverrideFields` table: name, kind (Number/Enum), min/max, integral
  flag, and enum values — plus `find_override_field`,
  `override_number_allowed`, `override_enum_allowed`.
- Engine `apply_strategy_override_file` now uses the schema for membership,
  bounds, enum validation, and JSON string-vs-number emission; the only
  field-specific logic left is `lot`'s 0.01-step/risk-cap and the
  `random_close_from<=to` coherence check, which a flat schema cannot express.
- The UI `symbol_baseline_ok` iterates `hft::kOverrideFields` and validates
  each value with the same helpers, so the UI accepts exactly what the engine
  accepts.

### P5 verification

- Build (MSVC Release, `build_verify`): `hft_mvp`, `hft_ui` link OK.
- 8 ctest suites: **100% passed (8/8)**.
- `--check-config` on all `config/*.json`: **14/14 exit 0**.
- Full-schema valid override (all 22 fields across XAUUSD/EURUSD/USDJPY/BTCUSD):
  **exit 0, `check-config: OK`**.
- Invalid battery (20 cases: unknown key/symbol, bad enums, `signal_mode=2`,
  `pair_slots` 0/1.5, `commission_points=1e6`, `lot` 0.001/99, `tp_points=2e6`,
  `pair_confirm_ms=900000`, `pair_tp_money=2e12`, `min_hold_sec=90000`,
  negative `exit_dev`/`window`/`entry_limit_offset`, duplicate key,
  `random_close_from>to`, non-numeric): **all exit 2**.
- No residual hardcoded per-field allow-list checks remain in `src/main.cpp`.

## P6 — adaptive base symbol vs broker suffix

Problem: the TwoLeg config named a broker spelling (`XAUUSDs`), so a base
symbol like `EURUSD` had no entry and the baseline combo could not offer it;
adding suffixes would otherwise force a config edit per broker change.

Changes:

- `include/hft/config.hpp`: new `hft::symbol_variant_of(base, candidate,
  extra_suffixes)` — conservative base↔variant matcher (exact; `._+#-` separator
  with ≤8 tail; bare `+`; 1–2 char bare alpha, 1-char lowercase; curated
  no-separator suffixes). A 3-letter all-caps tail (cross pair like
  `EURUSDJPY`) is rejected.
- `apps/ui/connections_ui.cpp`: `auto_match_wire()` fills `--wire-a/--wire-b`
  from the live terminal list only when exactly one entry matches the canonical
  base; >1/0 leaves the field to the operator. Config `symbol_suffixes` feeds
  the curated list. Applied on draw (prefs for next START).
- `config/twoleg_xauusd_mtsuffix/twoleg_xauusd.json`: `symbols` switched to the
  10 base symbols (matching `cfix_multiasset_live`), `max_instances: 24`
  (10 symbols × 2 twoleg engines = 20), per-symbol `point`/`contract_size`/
  `venue_contract_sizes`/`max_spread_points`/`hedge_mirror`, and
  `symbol_suffixes: "s,m,ecn,pro,pro+,raw"`.

### P6 verification

- Build (MSVC Release, `build_verify`): `hft_mvp`, `hft_ui` link OK.
- 8 ctest suites: **100% passed (8/8)**, including 20 new `symbol_variant_of`
  assertions (`tests/test_core.cpp`): `.m/.ecn/.pro/+`, `XAUUSDs`, curated
  `pro/ECN`, and rejections (`EURUSDJPY`, non-prefix, empty, `>8` tail,
  `-` inside tail).
- `--check-config` on `twoleg_xauusd` (10 base symbols): **exit 0**,
  `check-config: OK`; per-symbol `point` correct
  (XAUUSD 0.01, EURUSD/AUDUSD/… 0.00001, USDJPY 0.001, BTCUSD/ETHUSD 0.01).
- `--check-config` on every `config/**.json`: **0 failures**.
- Runtime: `--symbol=EURUSD` narrows to `EURUSD/A` + `EURUSD/B` only,
  `presets: 2` (filtered), no FATAL. (A space-separated `--symbol` is ignored —
  the CLI is `=`-only — so use `--symbol=EURUSD`.)

## Notes

- Verification used `build_verify` because a live `hft_mvp`/`hft_ui` session held
  `build_release/Release/hft_mvp.exe`. Once the live session was stopped,
  `build_release` was rebuilt and the full canonical gate re-run there:
  build OK, 8/8 suites, 14/14 `--check-config` exit 0, multi-symbol tp/sl + P3
  override reflected per symbol, the invalid battery all exit 2, and the
  `chaos_replay.json` smoke reached `state=running`.
- A stray `hft_ui.exe` that blocked linking was closed; the live engine process
  was left untouched.
- `--strategy-override` takes `=` syntax only (`--strategy-override=PATH`); a
  space-separated argument is ignored. Use `=` in scripts. The same is true for
  `--symbol` (`--symbol=EURUSD`); a space-separated value is ignored and the
  engine runs every configured symbol.
- Final canonical pass (after the UI was stopped and `build_release` rebuilt):
  build OK (`hft_core`, `hft_mvp`, `hft_ui`), 8/8 suites, 20/20
  `--check-config` exit 0, P6 twoleg 10-symbol `check-config: OK` with correct
  per-symbol points, `--symbol=EURUSD` narrowing to `EURUSD/A`+`EURUSD/B`
  (`presets: 2`), and the P5 valid multi-symbol override accepted with the
  invalid battery all exit 2.
