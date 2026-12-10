# config/ — index

Every JSON here is a runnable engine config: `hft_mvp.exe --config=config/<file>`.
Risk limits are explicit **risk guard** parameters, not hidden strategy alpha.
The Strategy Trading baseline shows and edits them; at START the UI writes
`risk_guard.ini` and passes it via `--risk-guard`. A config subfolder may carry
its own `risk_guard.ini`; the engine auto-loads that sibling file when no
explicit `--risk-guard` is supplied.

```ini
max_daily_loss=500
max_position_per_symbol=0.1
max_orders_per_hour=100
min_order_spacing_sec=120
max_open_positions=2
max_spread_slow_points=20
max_notional=0
<SYM>.max_position_per_symbol=1.0
<SYM>.max_notional=100000
```

`max_position_per_symbol` is in lots; `max_notional` is per order in account
currency (`0` = off). A per-symbol value overrides only that symbol. Raising a
symbol above the global lot cap requires both an explicit per-symbol position
cap and a positive notional cap; `--check-config` rejects the file otherwise.
Do not raise the global cap just to admit one lot.

The legacy `risk_limits.json` files were removed; values are now explicit
baseline/risk-guard inputs.

Naming convention: `<mode>_<venue-or-purpose>_<env>.json`
- **mode**: `cfix` (cFIX quote + EA/broker exec), `twoleg`, `replay`, `udp`.
- **venue/purpose**: what the pair is (e.g. `twoleg_mt5_mt5`, `multiasset`).
- **env**: `live`, `test`, `drill`, `discover`, `replay`.

## What actually wins at START (precedence)

These files are the **baseline only**. At START the engine applies (later wins):
1. this `${file}.json`,
2. `--cfix-symbols=<ini>` (UI cFIX symbol editor),
3. legacy `%LOCALAPPDATA%\hft-platform\connections.json` (DEPRECATED — only
   fills domains a named profile does not cover; a selected profile wins),
4. named profile `--ctrade-profile` / `--mt5|mt4-profile-a|b` (UI Connections:
   host/port/TLS/sender/target/sub/username/password + EA ports),
5. `--strategy-override=<ini>` (per-symbol thresholds),
6. `state/presets/*` (preset_autoload).

`--wire-a/--wire-b` beat `provider.<id>.symbol_map`. Run
`hft_mvp --config=... --print-effective` to see the winning source of every
connection field. So a value you "changed in the JSON" may be overridden by a
profile or legacy store — `--print-effective` tells you which.

## Live / operational configs

| File | Mode | Fast/quote | Slow/exec | Symbols | Notes |
|---|---|---|---|---|---|
| `cfix_multiasset_live.json` | cfix | cFIX (IC Markets, SecurityID map) | QuoDemo MT5 (EA) | 10 FX/metals/crypto | The main live multi-asset config. Per-symbol `<SYM>.point`, `provider.2.symbol_map`. |
| `twoleg_btc_live.json` | twoleg | venue 1 | QuoDemo (venue 2) | BTCUSD | Single-symbol twoleg live. |
| `twoleg_multi_live.json` | twoleg | venue 2 (QuoDemo) | venue 3 | BTCUSD, DOGUSD | Two-broker hedge, `combined_gap` exit. |
| `twoleg_xauusd_mtsuffix/twoleg_xauusd.json` | twoleg | venue 2 | venue 3 | XAUUSDs | Self-contained (own `risk_guard.ini`); uses MT `XAUUSDs` suffix + `symbol_map XAUUSD=XAUUSDs`. |

## Discovery / probe

| File | Purpose |
|---|---|
| `cfix_discover.json` | Walk the cFIX Security List (35=x/35=y) and dump id→name. |
| `probe_cfix.json` | Minimal cFIX logon + subscription probe. |
| `ab_live_cfix.json` | A/B EURUSD cFIX quote experiment. |

## Tests / replay (used by ctest or manual)

| File | Used by | Purpose |
|---|---|---|
| `chaos_replay.json` | `ctest` stop_acceptance | UDP + EA lost-REPORT chaos. |
| `twoleg_pair_test.json` | `ctest` pair_start_acceptance | TwoLeg group START. |
| `backtest_replay.json` | manual | Synthetic replay for `hft_backtest`. |
| `mvp_config.json` | manual | Tiny replay smoke. |
| `ea_udp_test.json`, `ea_executor_test.json`, `twoleg_udp_test.json` | manual | Loopback EA/UDP harnesses. |

## Drills (live ORDER-cycle verification)

`drills/` holds the four-scenario + single-cycle configs used in the live
verification (see `docs/pipeline/2026-12/f7-live-scenarios.md`):
`live_order_cycle_xauusd.json`, `live_s1_fast_vs_octa_mt4.json`,
`live_s2_twoleg_mt5_mt5.json`, `live_s3_twoleg_mt4_mt4.json`,
`live_s4_twoleg_mt5_mt4.json`.

## Contract note

Config JSON keys are a public API (`--check-config` is the contract: exit 0
valid, 2 invalid). Renaming a **file** is safe if every reference is updated
(CMake ctest, docs, UI prefs). Renaming a **key** is a breaking change.
