# AGENTS.md — hft-platform

Ground rules for any agent working in this repository. These are hard
constraints, not suggestions. They exist because this is a trading engine: a
"green" test run that is actually mis-scaled or wire-breaking is worse than a
red one.

## Repo map (where things live)

- `src/` — engine, one domain per subdir: `market_data/`, `strategy/`,
  `execution/`, `risk/`, `config/`, `ui/`, `persistence/`, `compliance/`,
  `metrics/`. `src/main.cpp` is the (large) engine entry; CLI + wiring live here.
- `include/hft/` — public headers (the `hft::` API). Frozen shm/wire types are
  here; do not reorder/shrink them (see Contract freeze).
- `apps/` — entrypoints: `apps/ui/` is the ImGui desktop UI; `apps/backtest`,
  `apps/compliance` are separate tools.
- `tests/` — custom `CHECK()` suites (8 ctest targets; see Build & test).
- `config/` — runnable engine configs. **Read `config/README.md` before picking
  one**; names encode mode/venue/purpose. `risk_limits.json` is loaded from the
  config's own directory.
- `models/` — ML model files loaded relative to repo root.
- `connectors/mt5`, `connectors/mt4` — MQL EA sources (+ compiled `.ex5`/`.ex4`).
  Wire changes require a manual MetaEditor recompile.
- `fuzz/` — libFuzzer harness + seed corpus.
- `third_party/` — vendored (mbedtls, imgui, ...). Do not edit.
- `docs/` — **start at `docs/INDEX.md`**. Pipeline reports under
  `docs/pipeline/YYYY-MM/`.
- `build_release/`, `build_gcc/`, `build_asan/`, `build_fuzz/`, `build_onnx/` —
  generated build dirs (gitignored). Never commit or edit.

## Build & test (read this first)

- **Always run tests from the repository root**, not from `build_release/`.
  Several tests load `models/...` and futures relative to CWD; running from the
  build dir produces false failures.
- Canonical gate (MSVC, the path CI uses):
  ```
  cmake --build build_release --config Release
  ctest --test-dir build_release -C Release --output-on-failure
  ```
  `ctest` and `cmake` may not be on PATH; they live under
  `...\BuildTools\...\CMake\bin\`.
- The test harness is a **custom `CHECK()` macro**, not GTest. Do not assume
  `TEST()`/`gtest`. New test cases go in `tests/*.cpp` and use `CHECK(...)`.
- There are **8 ctest suites**: `core, provider_registry, strategy_instance,
  connection_catalogue, connector_catalogue, roadmap, stop_acceptance,
  pair_start_acceptance`. The two `*_acceptance` suites spawn `hft_mvp.exe` and
  need the config named in `CMakeLists.txt` (`chaos_replay.json`,
  `twoleg_pair_test.json`). They bind loopback ports — **never run them while a
  live engine is running** (port clash, flaky TIMEOUT).
- Trust `ci.yml` + source over `docs/*.md` when they disagree (docs drift; e.g.
  coverage floor is 60 per CI, older docs said 30).

## Contract freeze (do NOT break without a version bump)

The following are external contracts. Changing them in place breaks the UI or
the MetaTrader EA, which cannot be tested in CI.

- **Shared memory layouts** (magic + version are the contract):
  - `hft_ui_bridge_v2` (`kUiBridgeMagic` HUI2 v2) — **FROZEN**
  - `hft_ui_meta_v1` (`kUiMetaMagic` UIM1 v1) — **FROZEN**
  - `hft_ui_bridge_v3` (HUI3 v3), `hft_ui_trades_v1` (UTR1),
    `hft_ui_symbols_v1` (USM1), `hft_ui_schedule_*` (USC1/USC2/USE1) —
    **additive only**: append fields / bump version, never reorder or shrink.
  - Rule: a new need for per-symbol or extra data in a frozen blob means a
    **new versioned struct (v-next)**, not an in-place edit of v2/v1.
- **EA wire protocol** (`src/execution/ea_executor.cpp`): line verbs
  `ORDER|`, `REPORT|`, `AUDIT|`, `AUDITEND|`, `SPEC|`, `SPECERR|`,
  `PROTECT|`, `PROTECTED|`, `PROTECTFAIL|`, `CANCEL|`, `LIST|SYMBOLS`.
  Any change requires recompiling `connectors/mt5/*.mq5` /
  `connectors/mt4/*.mq4` in MetaEditor (manual gate, not CI).
- **Config JSON keys are a public API.** `--check-config` is the contract:
  exit `0` = valid, `2` = invalid/refused. Do not rename/remove keys silently.
  `symbols` and `cfix_symbol` are **index-aligned (1:1)**; a mismatch is
  rejected.
- **Journal / preset formats**: journal record prefixes `O| C| P| S| R| A| D|`;
  preset file `schema` = 1. TFW tick file header magic `TFW1`; compliance CSV
  hash chain column layout. Treat all as append-only.

## Secrets

- Never print or log `CFIXAPI_PASSWORD`, `HFTFEED_PASSWORD`, `EA_AUTH_TOKEN`,
  `METRICS_TOKEN`, `HFT_ANCHOR_PRIVATE_KEY`. `--check-config` may only report
  `present|missing`, never the value.

## Config precedence (one order, visible)

A run's effective value is the result of these layers, applied in order (later
wins), and it must be inspectable, never a silent surprise:

1. `config/<file>.json` — baseline (repo config; **never modified by the UI**).
2. `--cfix-symbols=<ini>` (UI symbol editor) — replaces `symbols`/`cfix_symbol`
   + per-symbol economics for cfix mode.
3. **Legacy** `%LOCALAPPDATA%\hft-platform\connections.json` — **DEPRECATED**.
   Fills only domains a named profile does NOT cover (hftfeed always; cFIX/ports
   only when no matching profile is selected). A chosen profile **wins**; a
   stale demo host/username must not leak into a profile run.
4. **Named profile** `--ctrade-profile` / `--mt5|mt4-profile-a|b` (UI Connections)
   — authoritative for host/port/TLS/sender/target/sub/username/password and
   the EA feeder/executor ports. Passwords are DPAPI, decrypted by ProfileStore;
   never on argv.
5. `--strategy-override=<ini>` — per-symbol strategy/risk thresholds.
6. `preset_autoload` (`state/presets/*`) — restores per-symbol instances.

Wire symbol: `--wire-a/--wire-b` **win** over `provider.<id>.symbol_map` /
global `symbol_map`; venues A and B apply `symbol_map` symmetrically.

Rules:
- `hft_mvp --print-effective` prints the winning source of each connection
  field (config / --cfix-symbols / legacy / profile / --wire / symbol_map).
- `connections.json` is legacy: the UI no longer relies on it; do not add new
  fields there. New account/credential data goes in named profiles
  (`profiles/ctrade|mt5|mt4`).
- Do not make the legacy layer override a selected profile, and do not let
  `symbol_map` override an explicit `--wire`.

## Multi-asset correctness

- Price increment is **per symbol**: `<SYM>.point` overrides the global
  `point` (`cfg.point`). Resolve via `hft::resolve_symbol_point_px()` in
  `include/hft/config.hpp`. EURUSD is 5dp (0.00001), USDJPY 3dp (0.001),
  XAUUSD/ETHUSD 2dp (0.01), BTCUSD 1dp (0.1). Never scale trading math with a
  single global point for a mixed-asset config.
- Engine-scoped math (spread, gap, TP/SL, breakeven/trailing, PnL points, vol
  filter, execution offsets, per-trade journal) must use `eng->point_px`.

## Strategy override contract (UI <-> engine)

- The per-symbol override allow-list lives in **one place**:
  `include/hft/strategy_override_schema.hpp` (`hft::kOverrideFields`). The UI
  writer/validator (`apps/ui/connections_ui.cpp`) and the engine validator
  (`apply_strategy_override_file` in `src/main.cpp`) must both derive membership,
  bounds, enum values, and JSON string-vs-number emission from it. Do **not**
  reintroduce a hand-maintained key list in either place (M6 drift).
- Only strategy/risk thresholds are overrideable (`<SYM>.<field>`, keys per the
  schema). **Not** overrideable and config-only: `<SYM>.point`,
  `contract_size`/`venue_contract_sizes`, strategy type, `hedge_mirror`,
  `multileg_*`, ports, credentials, and all `risk_limits.json` limits.
- `tp_points`/`sl_points` resolve per symbol (`<SYM>.tp_points`/`.sl_points`,
  falling back to global `cfg.tp_points`/`cfg.sl_points`); the one-leg `tpsl`
  exit and risk sizing use the per-engine values.
- Override values apply **at START only** (read once at process start); there is
  no live mutation. The UI must warn and lock the editor while the engine runs.
- Value precedence: override file > `<SYM>.*` config > `risk_limits.json`
  default. UI shows a per-field source badge (cfg / risk / override).

## Exit behavior (A1–A4 contract)

- A stop-loss must never be held by `min_hold_sec` / randomized closure
  (`protect_sl_from_hold`, default on). Hold policy applies to TP/gap only.
- The spread-for-close gate holds TP/gap while a leg spread exceeds its cap;
  never an SL. Momentum gates always; TwoLeg/MultiLeg gate when
  `use_exit_spread_gate` is on.
- `tp_sl_anchor=entry|signal`: signal anchors on the strategy reference; the
  signal price is journaled (`O|` 8th field) and restored on restart. `signal`
  requires `order_venue=ea` or `--check-config` exits 2.
- `use_close_gap`/`close_gap_points`/`close_gap_start_delay_ms`/`tp_sl_anchor`
  are **per symbol** (`<SYM>.*`, fallback `cfg.*`) and in `kOverrideFields`.
  `use_close_gap` with TwoLeg `pair_slots>1` is refused (exit 2). All four are
  validated in the `--check-config` pass, not only at engine init.
- The lock models (`lock_type=buy|sell`, TwoLegLock, TwoLegSimpleHedge) are
  **not implemented**; only always-hedged `full` TwoLegStandard exists. Never
  close one leg of a hedge outside the (removed) roll path.

## Adaptive symbols (broker suffix vs base symbol)

- Config `symbols` holds the **base symbol** (`EURUSD`, `XAUUSD`), never a
  broker spelling. The broker's wire name (`EURUSD.m`, `EURUSD.ecn`,
  `EURUSD+`, `XAUUSDs`) is resolved at the wire layer, not in the strategy/risk
  keys, so parameters are keyed on the base symbol and survive a suffix change.
- Base↔variant matching is `hft::symbol_variant_of(base, candidate, extra)` in
  `include/hft/config.hpp`. It is deliberately conservative: exact match;
  separator suffix (`._+#-`) with a ≤8 tail; bare `+`; or a 1–2 char bare
  alpha suffix (1-char must be lowercase). A 3-letter all-caps tail
  (`EURUSDJPY`) is a different pair and must NOT match. An optional config
  `symbol_suffixes` ("m,ecn,pro") supplies curated no-separator suffixes.
- The UI auto-fills `--wire-a/--wire-b` **only when exactly one** terminal
  symbol matches the canonical base. Zero or multiple matches leaves the field
  to the operator (never guess a chart).
- One symbol per START: the UI passes `--symbol=<base>`; presets are filtered to
  the selected symbol. Multi-symbol in one process is a separate design.
- `--symbol`, `--strategy-override`, `--wire-a/b` use `=` syntax only
  (`--symbol=EURUSD`); a space-separated value is ignored by the CLI parser.

## Connections discovery (Catalogue / Connectors)

- Discovery (Catalogue "Find endpoints", connector registry panels) **only**
  fills `DiscoveredServer` rows / reads `connector_catalogue()`. It never writes
  engine config, opens a broker session, or carries credentials.
- `discover_from_registry` accepts `ConnectionKind::CTrader`/`Feed`/`Fix44` and
  skips `Deferred` connectors. New kinds use distinct tokens
  (`ctrader-venue`, `feed`); the legacy `ctrader` token still parses to
  `CTrade`, so old catalogue files keep their meaning.
- Listener scan (`list_local_listeners`) is UI-only because it needs
  `iphlpapi`, which `hft_core` does not link. Do not move it into `src/config/`.
- There is no separate Connectors tab; the registry is shown read-only inside
  each connector sub-tab.

## Working style

- One batch = one purpose = one commit. Do not mix a wire/shm/config-key change
  with an unrelated behavior refactor in the same commit.
- After each change: build + the relevant suite; run full `ctest` if core is
  touched; re-run `--check-config` on every `config/*.json` if config parsing
  changed.
- Do not touch `third_party/**`, `assets/**`, or generated build output.
- Keep `build_release/` artifacts out of commits.
- F2 (discovery review) and F6 (verification review) must be different sessions
  to avoid confirmation bias.
