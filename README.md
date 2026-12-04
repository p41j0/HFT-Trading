# HFT Platform — latency-arbitrage engine + desktop UI

C++20 low-latency trading platform modelled on the Westernpips Private 7
workflow: **fast FIX feed / broker quotes -> strategy -> risk -> execution**
across MT5 (EA bridge), cTrader FIX/OpenAPI and a FIX 4.4 fast leg. Includes a
Dear ImGui desktop observer/control surface (`hft_ui`), crash-recovery
(OrderReaper + position journal + startup reconciliation), Prometheus metrics
and a binary tick archive.

Live-verified on demo accounts (2026-11-21..23):

- **TwoLeg hedge** 2-broker: parallel ORDER_INTENT (both legs fire at once),
  orphan revert (unhedged leg closed immediately), combined-gap exit,
  per-leg MaxTP/SL arming, stacking up to `max_open_positions`, AUDIT ground
  truth (EA reports real position tickets).
- **OneLeg** momentum via **cFIX (IC Markets FIX API)**: XAUUSD id `41` ->
  execution on TradeQuo MT5 EA. Full cycles logged:
  OPEN SELL -> FILLED -> CLOSE (tpsl) -> FILLED -> **realized +$1.67** exact
  (fixed-point P&L), second cycle +$1.83.
- **hft_ui**: 8 tabs (Dashboard / Processors / Connections / Strategy Trading /
  Orders-Audit / Backtester / Workspace / Options), UI-P0 identity
  (DEMO/LIVE/REPLAY + account, second window `[OBSERVER]`), Datafeed Analyse
  (age/TPS/FRESH-STALE-NEVER),
  per-engine Protection panel (execution/slippage guards), engine audit trail
  with filters/CSV, UI-P1/P2 per-processor workspace (rail, per-provider
  Datafeed Analyse with average spread and TPS peak, 10 Hz price/gap chart
  with levels/markers/Save Trace, fill-level Orders journal with
  slippage/Execution/Execution2/P50/P95/CSV, Trades Discovery buckets with a
  read-only S20 summary reader, provider Feed compare with skew timeline and
  histogram, audit log, paused tick-gate matrix with CSV export, read-only UTC
  Schedule), persistent layout presets/options outside the repo, and an
  isolated `hft_backtest` runner (separate process, captured output, trace
  selection, all-venue execution-model overrides, Orders/Equity/Gap report
  views, baseline compare, CSV exports; no second `hft_mvp`). Commands remain
  two paths: Strategy Trading owns engine START TRADING / STOP TRADING (STOP
  blocks new entries, is a graceful shutdown and never a flatten; a TwoLeg
  START/STOP reaches both legs of the pair from one button);
  Processors owns per-engine START/STOP, Pause/Resume entries, and
  press-and-hold FLATTEN engine/PAIR/ALL. The Strategy Trading symbol per leg
  is a dropdown fed by the terminal's live Market Watch list (`LIST|SYMBOLS`
  over the EA wire, the cFIX subscription keys on FIX legs, cached as
  `LAST SEEN` when the engine is offline) — broker suffixes are read, never
  guessed.
  S17 Copier, S18 Remote, S19 Clicker and S23 Alerts are not included. DPAPI-
  encrypted connection profiles are stored OUTSIDE the repo. Connections also carries
  **Catalogue (S1)**: analyze MT5 `servers.dat` / INI exports, filter and
  latency-sort credential-free routing rows, prefill MT5/cTrade forms with an
  unsaved-edit guard, and run explicit offline readiness checks. Live Trades
  Discovery and terminal/broker checks stay deferred until market open.
  Connections also carries **Connector SDK (S25)**: a catalogue of all 41 WP7
  connector pages plus the native adapters, each labelled native / template /
  catalogued / deferred, with validated offline routing templates for FIX 4.4,
  crypto REST+WebSocket, ITCH and cTrader Open API, plus the native MT5/MT4 EA
  bridges. A template opens no socket, stores no credential and is not venue
  certification.
- **P0 recovery**: order watchdog (REPORT deadline -> AUDIT probe ->
  assume-no-fill), position journal, startup reconciliation gate (adopt /
  close-unknown / drop-stale). See `docs/runbook.md`.

Tests: **core suites + roadmap recovery suite + Windows stop acceptance** pass.

## Run (Windows)

Single entry point (recommended): run the UI, not the engine.

```bat
cd /d C:\workspace\hft-platform\build_release\Release
hft_ui.exe
```

In **Connections**, create an MT5 and/or MT4 executor profile and a cTrade
quote profile with `+`, fill the fields, press **Save**. Then open
**Strategy Trading**, choose the **OneLeg** or **TwoLeg** sub-tab, the executor
profile(s), the strategy symbol (from the config list, or typed manually) and
the venue symbol each broker terminal quotes, and press **START TRADING**. The
UI launches `hft_mvp.exe` hidden as its child, writes `engine_ui_last.log`, and
attaches to the bridge within ~500 ms. Engine argv carries the absolute config
path, the selected symbol and profile names only, never passwords. Closing the
UI does not stop the engine; **STOP TRADING** (hold 0.8 s) requests a graceful
shutdown, blocks new entries immediately and never flattens. A UI-launched
child that misses the 8 s window can be force-terminated from the same tab
(that path skips preset/venue-stat saves).

The same panel exposes **STRATEGY BASELINE** (min gap, max spread, lot, exit
mode, combined target, leg TP/SL of the selected symbol in the config).
When `Apply baseline at START` is checked, the UI writes the values to
`%LOCALAPPDATA%\hft-platform\strategy_override.ini`, outside the repo, and adds
`--strategy-override=<path>`. The engine validates the allow-list and the risk
lot cap before prepending the values to its in-memory config; repo config files
are never modified and the override contains no ports or passwords.

**Catalogue (S1)** in Connections imports an MT5 `servers.dat` / `.dat` or an
MT4 `servers.ini` / `.srv` export (bounded 8 MiB; credential-like file names
are refused; the MT4 terminal's own `servers.ini` is stored encoded, so only
an exported text file parses — the analyser fails closed and says so), filters
by text/kind (MT5, cTrade, FIX 4.4, MT4), sorts by name or measured latency,
and prefills the MT5/MT4/cTrade forms with the **Use** action after guarding
against unsaved editor fields. **Check** reports offline routing/profile
readiness and lists live terminal or FIX Trades Discovery as deferred;
**Ping** is an explicit TCP connect with no payload. The analyser form lives
inside the MT5 and MT4 sub-tabs, not the Catalogue tab. Rows live in
`%LOCALAPPDATA%\hft-platform\connection_catalogue.txt` outside the repo and
never contain logins, passwords or latency values.

**Connector SDK (S25)** in Connections is an offline breadth catalogue, not a
live adapter switch. It lists all 41 WP7 connector pages plus the native
adapters, labels each row `native` / `template` / `catalogued` / `deferred`, and
validates a routing spec before rendering bounded ASCII starter text for
FIX 4.4, crypto REST+WebSocket, ITCH and cTrader Open API, plus the native
MT5/MT4 EA bridges. `native` means the adapter exists in this repository (cFIX,
cTrader, generic FIX, MT5/MT4 EA, UDP/DPDK, replay); `template` means only the
offline text exists and the venue has not been certified. A `READY` result means
the template fields are complete, never that a logon, quote or Trades Discovery
check passed. Password, API-key and token inputs accept environment-variable
NAMES only; only the NAME is rendered and nothing is persisted. Live venue work
stays deferred until market opens with the real accounts.

The native MT4 feeder/executor sources are in `connectors/mt4/`. Both compile
clean under MetaEditor 4 (Allow DLL imports); attach/quote/fill/PROTECT/STOP
and partial close were demo-accepted on Exness-Trial9, including a pending
order expiring at the broker and both broker acceptance and rejection of the
PROTECT bracket (`PROTECTED` / `PROTECTFAIL`).

Engine-first CLI remains supported. `--config` is resolved against the current
directory; an explicitly supplied missing file is fatal (exit `2`):

```bat
cd /d C:\workspace\hft-platform\build_release\Release
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json --check-config
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json
```

Named profiles can be selected by argument instead of the legacy DPAPI store:

```bat
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json ^
  --symbol=XAUUSDs --mt5-profile-a="TradeQuo A" --ctrade-profile="ICM cFIX"
```

`--mt4-profile-a=` / `--mt4-profile-b=` select MT4 executor profiles from the
same store (mutually exclusive with the MT5 variant for that leg).
`--wire-a=` / `--wire-b=` set the broker-terminal symbol per leg. START from
the UI always passes the effective value (an empty field means canonical);
an engine-first launch without them falls back to
`provider.<venue>.symbol_map`, then the global `symbol_map`.

From `build` use `..\config\...`; from `build\Release` or
`build_release\Release` use `..\..\config\...`. If the path is wrong the engine
opens no `20003`/`21003` listeners and the MT5 EAs log `err=5272`.
See [`docs/runbook.md`](docs/runbook.md) §3/§7.

## Architecture & docs

- `docs/architecture.md` — process model, data flow, bridge protocol,
  execution venues, recovery design, security posture.
- `docs/runbook.md` — build, startup order, EA attach, tokens, incident
  playbooks, recovery procedures.
- `docs/ui.md` — desktop UI (UI-P0 + UI-P1/P2): layout, tokens,
  identity/observer, named connections + Strategy Trading START/STOP, catalogue analyzer,
  connector SDK, feed & guard panels, flatten safety, workspace/Schedule,
  Options, isolated Backtester, bridge v2 + meta/schedule v1, verification.
- `docs/colocation.md` — VPS/co-location decision matrix & latency budget.
- `docs/usage.md` — end-to-end usage: build, MT5/MT4 EA attach, live startup,
  UI controls, recovery/watchdog playbook, compliance exports, backtest,
  bench, chaos/fuzz, CI, troubleshooting.
- `docs/code-review-2026-11-24.md` — full core review before the UI/UX stage:
  scope, 20 findings (all fixed), verification matrix, residual risks.

## Layout

    CMakeLists.txt                 targets: hft_core, hft_mvp, hft_ui,
                                   hft_tests, hft_tests_provider,
                                   hft_tests_strategy_instance,
                                   hft_tests_connection_catalogue,
                                   hft_tests_connector_catalogue,
                                   hft_tests_roadmap
    include/hft/
      types.hpp                    fixed-point Px (1e-8) / Lots (1e-2) + parse
      market_data.hpp              TickBuffer SPSC, FIX parsers, sources
      fix_session.hpp              FIX 4.4 market-data session (L1)
      fix_order_session.hpp        FIX 4.4 order session (35=D/35=8)
      ctrader_session.hpp          cTrader Open API (TLS, protobuf)
      ea_executor.hpp              MT5 EA bridge: orders, reports, AUDIT/POS
      provider_registry.hpp        S2 provider roles, handles, quote state
      strategy_instance.hpp        S3 strategy tab lifecycle + .preset JSON
      execution.hpp                IOrderVenue + audit virtuals
      recovery.hpp                 OrderReaper, PositionJournal, reconcile plan
      strategy.hpp                 momentum, meanrev, signals, macro/gap
      two_leg_spread / ml_alpha    hedge strategy + linear ML alpha
      online_learner.hpp           online weights, A/B promotion, checkpoints
      risk.hpp                     RiskLimits, RiskManager (4 ordered checks)
      position.hpp                 PositionKeeper (report-driven, exact P&L)
      scheduler.hpp                per-symbol routing + priority round-robin
      trading_schedule.hpp          UTC working hours + news blackout gate
      ui_bridge.hpp                shared-memory snapshot/audit/command rings
      ui_schedule.hpp              optional S20 schedule diagnostics mapping
      ui_trades.hpp                optional UI-P1 confirmed-close journal
      connections.hpp              legacy single DPAPI profile store
      connection_profiles.hpp      named MT5/cTrade DPAPI profiles (outside repo)
      connection_catalogue.hpp    S1 credential-free MT5 server catalogue
      connector_catalogue.hpp     S25 offline connector descriptors + templates
      metrics.hpp tick_writer.hpp config.hpp tls_socket.hpp
    src/                           implementations (one per component)
    apps/ui/main_ui.cpp            hft_ui desktop app (ImGui Win32/DX11)
    apps/ui/schedule_ui.cpp        S22 live scheduler editor (additive mapping)
    src/ui/ui_schedule_v2.cpp      S22 profile diagnostics + edit ring shm
    src/ui/ui_trades.cpp           UI-P1 confirmed-close journal shm
    connectors/mt5/                MqlPriceFeeder.mq5, MqlTradeExecutor.mq5 (demo-accepted)
    connectors/mt5/README.md       MQL5 attach, protocol and demo acceptance
    connectors/mt4/                MqlPriceFeeder.mq4, MqlTradeExecutor.mq4 (demo-accepted)
    connectors/mt4/README.md       MQL4 DLL-import, protocol and demo acceptance caveats
    connectors/ctrader/README.md   cTrader connector notes
    config/                        run configs + risk_limits.json
    tests/test_core.cpp            core + S7/S10/S14/S20/S21/S22 behavior
    tests/test_provider_registry.cpp  S2 registry/Start gate suite
    tests/test_strategy_instance.cpp   S3 tab/preset/clone suite
    tests/test_connection_catalogue.cpp S1 MT5 server catalogue suite
    tests/test_connector_catalogue.cpp  S25 connector SDK/template suite
    tests/test_roadmap.cpp         recovery suite (reaper/journal/reconcile)
    tools/                         screenshot, tick reader, scanner, supervisor, ML trainer
    third_party/                   imgui, mbedtls (vendored)

## Build

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build
    ctest --test-dir build --output-on-failure   # all suites

Windows: MSVC 2022 (build_release used in the field). Run `hft_ui.exe` from
`build_release/Release` so the bundled JetBrains Mono font loads. Run tests
from the REPO ROOT (the ML fixture `models/` is resolved relative to CWD).

## Modes (`"mode"` in the config JSON)

| mode | fast leg | slow leg / execution |
|---|---|---|
| `replay` | deterministic `data/*.fix` | replay fixtures |
| `udp` | UDP :20001 | UDP :20002 |
| `dpdk` | `DpdkSource` (Linux, optional) | MT5 EA feeder |
| `hftfeed` | hftfeed.com FIX 4.4 (trial postponed) | MT5 EA feeder |
| `cfix` | cTrader FIX API quotes (IC Markets) | MT5 EA feeder |
| `cfix-demo` | replay | live cFIX quotes |
| `twoleg` | MT5 feeder A | MT5 feeder B + EA executors A/B |

Execution venues (`"order_venue"`): `stub`, `fix` (FIX 4.4), `cfixapi`,
`ctrader`, `ea` (MetaTrader EA bridge, MT5 or MT4, multi-venue in twoleg mode;
loopback only, optional `EA_AUTH_TOKEN`; MT4 attach/quote/fill/PROTECT/STOP was
accepted on an Exness-Trial9 demo terminal, including partial close with the
hedging remainder ticket, a pending order expiring at the broker, and both
PROTECT acceptance and broker rejection).

## Configuration highlights

- Symbols & per-symbol overrides: `"symbols": "XAUUSDs,BTCUSD"` plus keys like
  `"XAUUSDs.engines": "momentum"`, `".point"`, `".contract_size"`,
  `".max_spread_points"`.
- Risk: `config/risk_limits.json` (daily loss, position cap, order rate,
  min order spacing, max spread) + `max_open_positions`, stale gate
  `stale_limit_sec`, readiness gate `startup_cooldown_sec`.
- Entry hours (S20/S22, off by default): `schedule_enabled`,
  `schedule_start_utc`/`schedule_end_utc` (`HH:MM`), `schedule_days`,
  `schedule_news_blackouts` (absolute UTC priority windows), optional
  `schedule_timezone` (`UTC`, `America/New_York`, `Europe/London`; DST is
  automatic) and `schedule_holidays` (`YYYY-MM-DD` one-off or `MM-DD` annual,
  CSV). Working hours and date holidays use the selected wall clock; news
  stays absolute UTC. A holiday yields `HOLIDAY` and blocks entries all day.
  Gates **new entries only** (exits always run); `schedule_close_all: true`
  additionally flattens every open position once on entering `CLOSED`,
  `NEWS BLACKOUT` or `HOLIDAY` (WP7 Scheduler Close All). Named profiles:
  `schedule_profiles: "asia,london"` plus
  `schedule.<id>.enabled/start_utc/end_utc/days/timezone/holidays/
  news_blackouts/close_all`; a tab links through its preset `scheduler` field
  (`global` or a profile id), and unknown links are dropped/block, never
  opened. Any enabled malformed block/profile is fatal exit `2`. The Schedule
  workspace is observable per profile and can apply a live process-memory
  window or re-link a processor through the additive
  `hft_ui_schedule_edit_v1` ring; it never writes repo config (a link may
  update that tab's existing preset when preset autosave is already on).
- Emergency close reconciler (S7, `order_venue: "ea"` only):
  `emergency_reconciler_sec` (seconds, default `5`, `0` = off) asks the
  terminal for `POS`/`AUDITEND` and compares that list with the
  report-driven book. A mismatch closes every broker ticket on the symbol,
  clears the local book and pauses new entries for `emergency_resume_sec`
  (default `60`). Requests are skipped while any order, close or pair is in
  flight; stale snapshots are discarded. Disabled in account fan-out mode.
  A broker ticket the book does not know (manual trade, another instance,
  leftover from a restart) is reported as `EMERGENCY unknown ticket` and
  closed too, so a stray position cannot sit next to managed ones. Verified
  against the real engine with a loopback EA: `unknown ticket` -> close sent
  -> `entries paused` -> book reset.
- Session Control (S7, all order venues): per symbol,
  `session_initial_balance_pt` and `session_max_drawdown_pct` (both default
  `0`; the gate needs both `> 0`) define a synthetic session balance in
  **price points**, not money. Equity is `initial + closed profit + floating
  profit` in points; the threshold trails the session peak at
  `peak - peak * pct/100`. At or below it, **new entries** latch off until
  engine restart, while exits/TP/SL/recovery keep running. `initial=0` with a
  non-zero percentage is a fatal config error rather than an immediate silent
  stop; `0/0` disables the feature. `--check-config` prints the effective
  session line.
- Smart Close (S10, off by default): `smart_close_enabled` closes a leg (or
  the whole hedge pair, judged on both legs) as soon as the adverse
  difference between the signal price and the fill reaches
  `smart_close_slippage_pct` (default `80`) percent of the signal edge.
  `smart_close_adjust_tpsl` (default `true`) measures TP/SL from the fill,
  so the same slippage is not paid twice.
- Volume management (S12): `volume_risk_pct` sizes from
  `account_equity * pct/100 / (sl_points * point_value_per_lot)`;
  `volume_equity_divider` sizes `equity / divider`; with both `0` the fixed
  `lot` is used. Results floor to `volume_step_lots` (`lot_step` alias) and
  clamp to `volume_min_lots`/`volume_max_lots` (`min_lot`/`max_volume`
  aliases). `ntrades` sends one single-leg entry as N parallel children on
  the same grid, summing exactly to the sized volume; a TwoLeg hedge stays
  one pair per signal (stack with `max_open_positions`).
- Provider trace (S20, off by default): `trace_enabled` writes
  `settings_<session>.xml` (no credentials) plus a binary `<provider>.ticks`
  per venue under `trace_dir`; `trace_quotes_csv` adds `qu_` quote CSVs and
  every session writes `db_<engine>.csv` order events. Runtime summaries
  carry Trades Discovery (order duration, fill under 1 s share, hold time,
  win rate, `fast_loss_pct` = fast losers / closes under 1 s, and
  `toxic_pct` = fast losers / all closes) and Feed Speed Compare (paired
  provider updates on the host receive clock, window
  `trace_feed_window_ms`).
- Broker-side Real TP/SL (S8, MT5/MT4 EA bridge, off by default):
  `broker_tp_sl_enabled` (accepts `1` or `true`) sends an absolute `PROTECT`
  bracket for every filled single-leg ticket (`tp_points`/`sl_points` plus
  `broker_tp_pad_points`/`broker_sl_pad_points`). `breakeven_points` moves the
  SL to the fill, `trailing_points` trails it at `trailing_step_points`, and
  updates are throttled by `protect_throttle_ms`. The engine records the level
  the terminal actually installed (`PROTECTED` answer), because brokers clamp
  SL/TP to their stops level; an identical request is not repeated, so a clamp
  cannot turn into an `OrderModify` loop. TwoLeg pairs are deliberately excluded:
  their combined exit closes both legs as one unit, so a per-leg bracket could
  leave the sibling naked. The engine TP/SL remains the fast path; the broker
  level is the disaster bracket.
- Provider registry (S2): every venue an engine can read or execute on is a
  stable `Provider` handle with a role (`FAST`, `SIGNAL`, `SLOW`, `BACKTEST`),
  connector type, symbol map and execution policy. The optional CSV key
  `providers` declares the roster (`"FAST:1,SIGNAL:4,SLOW:2,BACKTEST:9"`);
  empty derives it from `fast_venue_id`, `fast_venues`, `signal_venues`,
  `slow_venue_id`, `legb_venue_id`, `engine_venues`, `multileg_venues` and
  `hidden_*_venue`. Per-provider metadata uses
  `provider.<venue>.name|connector|symbol_map|exec_policy|symbols` (no
  credentials). Start is fail-closed per served symbol: no new entry fires
  until every live provider has quoted every configured symbol it serves;
  recovery, exits and emergency flatten are not gated. `BACKTEST` providers
  never gate Start and need no feed/execution route. Caps: FAST 5, SIGNAL 1,
  SLOW 8 (S14), BACKTEST 16, total 32; at least one SLOW is required
  (FAST may be absent in a pure TwoLeg process). `--check-config` prints the
  full roster and the normal run logs `START providers waiting: ...` then
  `START providers ready: N live provider(s) quoted`.
- Strategy instances (S3): each engine is a named tab (`EURUSD/A`, `EURUSD/B`,
  ...) with an explicit lifecycle `running`, `paused` or `stopped`, its own
  realized/floating P&L in points and account currency, signal/order/fill/close
  counters, and a link to the process-wide UTC scheduler (`"scheduler":"global"`).
  Stopped and paused tabs keep managing open legs and exits but cannot create a
  new entry; stop, pause and resume are per-tab UI commands. Tabs persist as flat
  JSON `.preset` files under `preset_dir` (`preset_autoload`/`preset_autosave`).
  A base tab's endpoints and engine list stay config-owned; its preset restores
  lifecycle state across restarts. A preset whose `instance` is not in the config
  roster is instantiated as an extra **stopped** tab for any self-contained
  strategy (momentum, meanrev, leadlag, rangefade, microrev, vwaprev, imbalance,
  ml_alpha). Pair strategies (`twoleg`/`hidden`/`multileg`) reject tab cloning
  because their pair book and sibling handshake are process-owned. Preset files
  never contain credentials: credential-like keys are rejected, writes are
  temp-file + readback + rename, and every field is range-checked. `--check-config`
  prints the instance directory and one `preset : ...` line per discovered
  preset file.
  Runtime tab commands are published through the additive `hft_ui_bridge_v3`
  mapping (v2 and meta v1 layouts stay frozen): per-tab start/stop/pause/resume,
  save/load preset, clone, and targeted flatten. Load is accepted only for a
  stopped, flat tab with no in-flight order and no fill/close/P&L history; clone
  always creates a new stopped tab, so a reconfiguration can never silently
  reset an existing book.
  Demo: `preset_dir: "state/presets"`, `max_instances: 8` (1..32, base + clones).
- Tab observability (S26): the Processors workspace reads the additive
  `hft_ui_bridge_v3` snapshot and renders one row per strategy tab: status light
  and text, signals, orders, fills/closes, realized/floating points, session
  currency P&L and mark, plus account-level session P&L and estimated equity.
  The selected tab exposes Start/Pause/Resume/Stop, Save preset, Load preset
  (stopped + flat + history-free only), Clone (new tab starts stopped) and an
  armed Flatten. Frozen `hft_ui_bridge_v2` and `hft_ui_meta_v1` stay untouched
  so either side can run an older build.
- Confirmed-close journal (UI-P1): the engine also publishes the additive
  `hft_ui_trades_v1` ring (newest 256 FILLED closes) with fixed-point
  entry/exit/requested prices, entry and exit adverse slippage, Execution and
  Execution2 fill latency, hold time, realized points/currency and close
  reason. The workspace Orders tab derives P50/P95 and exports the filtered
  rows as CSV; Discovery derives hold buckets, under-100 ms / under-1 s share,
  zero-slip share and win rate per bucket from the same window. An older engine
  without the mapping falls back to the audit ring and labels the journal as
  off. Frozen v2/meta v1 layouts are not changed.
- Multi provider (S16, OneLegMulti): `fast_venues` is a CSV of extra FAST
  reference venue ids in addition to the primary `fast_venue_id`;
  `signal_venues` adds reference-only SIGNAL providers that refresh the same
  best-tick gap but never execute. Execution stays on `slow_venue_id`, and the
  staleness gate needs every execution leg plus at least one reference
  provider. Provider ids `4,5,...` map to `extra_feed_ports`; ids are rejected
  in twoleg mode (the hedge owns both execution legs). `signal_venues` stays
  a separate SIGNAL role and is never merged into the FAST reference set.
- Multi-leg spread (S14): `<SYM>.multileg_venues` names >= 3 broker venues;
  the per-symbol engine list must contain one `twoleg` engine per venue and
  `<SYM>.engine_venues` the matching ids. Every venue needs an EA route/feed
  (`ea_port`/`ea_port_b` or `extra_ea_ports`/`extra_feed_ports`). The strategy
  picks the cheapest ask vs the richest bid across the whole N-book, BUYs the
  cheap venue while the rich venue is mirrored SELL; one pair per symbol and
  the same `combined_target_points` exit as TwoLeg. Optional
  `<SYM>.multileg_multipliers` ("1,1,1"...) normalises a provider that
  quotes in a different price unit, and `<SYM>.multileg_confirm_ms`
  (confirmation persistence) delays entry until the same pair stays above the
  threshold for that time. Example:
  `"XAUUSDs.multileg_venues":"2,3,4", "XAUUSDs.engine_venues":"2,3,4",
  "XAUUSDs.engines":"twoleg,twoleg,twoleg"`.
- Per-venue contract size (S14): `<SYM>.contract_size` is the symbol default
  (units per 1.00 lot). `<SYM>.venue_contract_sizes` overrides it per broker,
  e.g. `"2:100,3:100,4:100,5:100"`; a global `venue_contract_sizes` map can be
  used below the per-symbol key. Each engine uses its own venue contract for
  P&L, volume sizing, margin and notional. The strategy `point` is NOT the
  broker point and is never derived from broker digits: 3-digit XAUUSD keeps
  `point: 0.01`, so USD per strategy point/lot stays `contract * point` and the
  broker's 0.001 point is simply 1/10 of it. Do not inflate the contract size
  to make broker points look equal; that would also inflate reported P&L.
  On SPEC the engine prints `ECON` with both USD/strategy-point and
  USD/broker-point. A four-terminal example (two MT5, two MT4; the 3-digit
  Exness account is hosted by the Octa MT4 process) is
  `config/multileg_xauusd_live/multileg_xauusd_live.json` (its
  `risk_limits.json` raises `max_open_positions` to 10).
- OneLegHidden (S15): `"XAUUSDs.engines":"hidden,hidden"` with exactly two
  slow venues (`engine_venues`) and a third FAST reference venue
  (`hidden_fast_venue`, default `fast_venue_id`). The FAST quote versus the
  primary SLOW quote triggers a simultaneous entry on both slow brokers:
  primary in the signal direction, hedge opposite. At `hidden_release_ms`
  (default `1000`) the hedge leg is closed; once the broker confirms it flat,
  the primary keeps running with the normal `tpsl` exit - the visible broker
  history ends with one leg. The
  venues must be distinct and available in `twoleg` mode; per-symbol keys
  override the process-wide ones.
- FIX TLS and session logs (S24): `<venue>_ssl` (`cfix_quote_ssl`,
  `cfix_trade_ssl`, `hftfeed_ssl`, `orderfix_ssl`) wraps that session in
  implicit TLS on the same port, with the usual CA verification
  (`third_party/ca-bundle.crt`, override `HFT_CA_BUNDLE`). `<venue>_tls`
  currently accepts `TLS12` only: the vendored mbedTLS 3 backend is TLS 1.2,
  so any other value is a fatal startup error rather than a silent plain-TCP
  downgrade. `fix_log_enabled` + `fix_log_dir` (default `state/fixlog`) write
  `<session>-<host>.messages.current.log` / `.event.current.log`
  pairs with tags 554 and 925 redacted; `--check-config` prints the effective
  TLS/log settings (never passwords).
- Position-aware momentum (off by default):
  `momentum_position_aware` (per-symbol or global, non-zero = on) feeds the
  engine book into the strategy: while a net position is open, an
  OPPOSITE-side signal is suppressed instead of silently reversing the book
  (same-direction stacking up to `max_open_positions` still works), and the
  tpsl exit then closes the position on its own target. Legacy reverse-on-
  opposite-signal semantics remain the default.
- Cost model (WP7 parity): `signal_mode` (0 = mid/mid, 1 = tradable
  fast.bid-slow.ask / fast.ask-slow.bid), `commission_points` added to the
  entry threshold together with the live slow spread.
- S4 gap engine (momentum): `gap_auto_shift` (`off|ticks|time|both`, Median or
  BidAsk, `gap_shift_wait_filled`), manual `gap_shift_bid_points`/
  `gap_shift_ask_points`, spread filters (current/average, fast/slow) plus
  exit-side `gap_exit_max_*`, `gap_fast_coef_period`/`gap_min_fast_coef`,
  `gap_min_gap_fast_points`/`gap_fast_ticks`, `gap_min_tps`/`gap_tps_window_ms`,
  `gap_confirm_ms`/`gap_confirm_points`, `gap_slow_jump_points` (with ms and
  cooldown), `gap_bad_data_limit`/`gap_bad_data_max_spread_points` and
  `gap_freeze_ms`. Defaults are off; malformed values fail startup.
- S11 execution policy (MT5 EA, optional): `exec_magic`, `exec_comment`
  (<= 31 printable ASCII, no `|`), `exec_fill` (`auto|fok|ioc|return`),
  `exec_deviation_points` (0..10000), `exec_pending_ttl_ms` (0..86400000,
  0 = GTC), `exec_open_type` (`market|limit|stop|postonly`) and
  `exec_open_offset_points`. Keys accept `<SYMBOL>.` overrides. The POLICY
  suffix is only emitted when configured, so an unconfigured engine keeps the
  legacy ORDER wire. `exec_close_type` accepts only `market` - a pending
  opposite order opens a new hedging position, so the WP7 Close
  Limit/Stop/TP/SL variants map to `exit_mode` (tpsl / combined_gap /
  at_mean) plus the `broker_tp_sl_enabled` bracket instead of a close order
  type; the EA always closes by position. `exec_placed` accepts
  `expert|auto|any` (MT5 always reports Expert; `manual` cannot be produced).
  `exec_ignore_wrong_side` must be 0: the engine is structurally flat at
  entry (pair lock + `max_open_positions` stacking cap), so the WP7
  IgnoreSignalWrongSide flag is a validated no-op, never a silent disable.
  Everything else in the S11 matrix is functional: Open
  Market/Limit/Stop/PostOnly with offset, PendingLifetime
  (`ORDER_TIME_SPECIFIED` in the EA), Fill FOK/IOC/RETURN validated against
  the broker SPEC with an Auto fallback on closes, Magic/Comment/Deviation.
  Recompile the EA once to pick up POLICY parsing.
- S12 broker symbol specs (MT5 EA, additive): after each EA attach the engine
  sends `SPEC|<symbol>`; the EA answers
  `SPEC|sym|digits|point|min_lots|max_lots|lot_step|stops|freeze|fills`
  (`fills` = `fok,ioc,return,boc` subset or `-`; stops/freeze in points) or
  `SPECERR|sym|reason`. The engine logs the reply and replaces the copied
  `volume_min_lots`/`volume_max_lots`/`volume_step_lots` with the terminal's
  real grid for S12 sizing; every ORDER lot is also checked against that grid
  by the executor. If `exec_fill` names a mode absent from `fills`, NEW entries
  are blocked while closes fall back to Auto so risk cannot be trapped. A
  broker point different from config is reported as a warning (gap/SL units
  stay on the reviewed config). Follower accounts in the fan-out are asked too
  and their mirrored lots are rounded to the follower's own reported grid. An
  older EA that never answers keeps the config fallback. Recompile the EA once
  (same build as S11).
- Protective guards (own-trades mode, latch until engine restart):
  `exec_guard_enabled`, `exec_guard_threshold_ms`, `exec_guard_max_total`,
  `exec_guard_max_consecutive` pause new entries on slow fills;
  `slip_guard_enabled`, `slip_guard_points`, `slip_guard_max_total`,
  `slip_guard_max_consecutive` pause on excess adverse slippage. Exits are
  never blocked. `slip_guard_*` keeps working in external-provider mode.
- External-provider Execution Control (S5, off by default, real test account):
  `exec_probe_enabled`, `exec_probe_port`, `exec_probe_symbol` (empty = first
  strategy symbol), `exec_probe_lot` (minimum `0.01`, default `0.01`),
  `exec_probe_threshold_ms` (default `1500`), `exec_probe_period_sec` (default
  `30`), `exec_probe_timeout_ms` (default `5000`, must be `>= threshold` and
  `<= period`) and `exec_probe_magic` (default `990099`). A **dedicated EA
  listener on a separate test account** receives a real Buy market order and
  an immediate close; the slower of the two execution times is compared with
  the threshold. Slow / offline / ambiguous fails closed: new entries pause.
  A later fast probe reopens entries automatically (no restart needed for a
  clean slow probe). `exec_probe_enabled` and own-trades `exec_guard_enabled`
  are mutually exclusive; the probe port is rejected if another listener
  already owns it. Probe orders never enter the strategy keeper, risk,
  journal, compliance or fan-out path. An ambiguous probe (lost link or
  timeout while a test position/close is unconfirmed) latches until restart
  and requires checking the test account manually.
- Holding-time masking: `min_hold_sec` (MinOrderTime) plus
  `random_close_from_sec` / `random_close_to_sec` (Randomized
  Closure) gate every exit of that engine. All keys accept
  `<SYMBOL>.<key>` overrides.
- TwoLeg: `hedge_mirror`, `exit_mode: "combined_gap"`, `combined_target_points`,
  `leg_tp_points`, `leg_sl_points`, `pair_confirm_ms` (the SAME cheap leg must
  stay above `min_gap_points` for this long before entry; rotation to the other
  leg restarts the timer, default 0 = immediate) and the S13 basket money exit
  `pair_tp_money` / `pair_sl_money` (account currency, aggregated unrealized
  P&L of BOTH legs; TP closes at `>= pair_tp_money`, SL at
  `<= -pair_sl_money`, 0 = off). The money exit is evaluated on both legs'
  live marks, bypasses the per-leg MaxTP arming latch and is not
  shifted by `smart_close_adjust_tpsl`; it still honours MinOrderTime /
  Randomized Closure, a retry after a rejected close, and an in-flight close.
  Pair-slot/grid/basket semantics (S13): `pair_slots` (1..8, default 1)
  allows N live pairs per symbol through a slot book keyed by the primary
  order id - each slot exits on its own combined gap;
  `pair_slot_wait_ms` (WaitBeforeNewSlot) holds the next signal until the
  wait elapses since the previous open; `pair_slot_dd_points`
  (DrawdownPerSlot) closes a slot whose combined points fall the configured
  distance below its peak and latches new slots off until restart. All keys
  accept `<SYMBOL>.` overrides and fail closed on malformed values.
  `pair_slots=1` keeps the historical one-pair-per-engine behaviour exactly.
  Each pair still consumes two `max_open_positions` slots / two broker
  tickets, and entry is event-driven - there is NO martingale or
  averaging-down mode. The exit is a basket exit: closing one leg closes its
  twin in the same pass, and the combined-gap/money thresholds use both legs'
  marks. `close_all_positions` still walks every open ticket because hedging
  accounts can carry manual/orphan/recovered tickets; those are safety-closed,
  not an entry mode.
- Security: secrets ONLY via env (`CFIXAPI_PASSWORD`, `HFTFEED_PASSWORD`,
  `EA_AUTH_TOKEN`, `METRICS_TOKEN`, ...) or DPAPI profiles written by the UI
  Connections tab (`%LOCALAPPDATA%\hft-platform\profiles\`); the legacy
  `connections.json` store is still read. Engine argv has profile names only,
  not passwords. Nothing secret in configs.
- Recovery: journal `state/positions.journal` (O/C + P pair records), EA AUDIT
  ticket snapshots, watchdog 5 s REPORT deadline + 3 s probe window, resting
  order sweep at startup.
- Compliance anchor (R-06): `compliance_anchor_path` + `compliance_anchor_every`
  write ECDSA P-256 checkpoints (`A|1|…`); the signing key path is env-only
  (`HFT_ANCHOR_PRIVATE_KEY`), never a repo config. Verify with
  `hft_compliance --verify-anchor`.
- Persistence: `persist_ticks` -> `ticks/TFW1` binary (kdb/ClickHouse
  importable); metrics `metrics_port` (loopback, optional bearer token).

## Desktop UI (`hft_ui`)

UI-P0 safety batch: window/app title carry DEMO/LIVE/REPLAY + host + account
(+ `[OBSERVER]` for a second read-only UI); alert strip for stale engine, gated
entries, guard trips, stale feeds and clock drift; Datafeed Analyse per leg
(source, bid/ask, spread, last-tick age, TPS, FRESH/STALE/NEVER); per-engine
Processors table with Protection (execution/slippage counters, spacing and open
positions); Pause/Resume entries, START/STOP, FLATTEN engine / PAIR (twoleg expands
to the sibling leg) / ALL with a 5 s arm, a 0.8 s press-and-hold on both the arm and
the confirm click, countdown and Esc cancel; Connections is a
named-profile manager (`+`, Save, Delete with confirmation, saved list) for MT5,
MT4 and cTrade/cFIX; **Test ports** reports loopback EA listeners without connecting,
**Test TCP** probes the cFIX quote endpoint without logon, and a profile save
while an engine is live raises **RESTART REQUIRED**. Strategy Trading is its own
top-level tab (OneLeg / TwoLeg submenus, one strategy symbol plus a venue symbol
per leg, MT5 or MT4 executor); START TRADING launches
`hft_mvp.exe` as a hidden child with `--symbol` and profile **names** only; the
password stays DPAPI, outside argv and the repo. STOP TRADING (hold 0.8 s) pushes
an additive `EngineShutdown` command: blocks new entries when drained, then a
graceful journal/venue-stats/preset flush, never a flatten. FIX 4.4 is shown
read-only and postponed. Orders/Audit is
newest-first with engine/kind/text filters, hold, copy, CSV export and clear view;
risk-reject and guard-trip rows use the `REJECT` kind with a `RISK` prefix and are
throttled to one row per engine/gate per 30 s while the gate keeps rejecting;
Backtester is isolated: RUN spawns `hft_backtest.exe` (never a second `hft_mvp`)
with stdout/stderr captured under `%LOCALAPPDATA%\hft-platform`, shows PID/
exit status and a read-only output pane, and has STOP for that child only.
UI-P2 adds the F1 operator checklist/glossary, a Ctrl+K command palette that is
navigation and UI-toggle only (no orders), runtime font scale 100/125/150%,
high-contrast and compact appearance, a local sound alert, and detached
read-only Chart/Orders windows whose positions persist in `hft_ui_layout.ini`.
F5 START/STOP is accepted only on the visible Processors tab with fresh meta;
Ctrl+Shift+F only arms the visible FLATTEN ALL confirmation, which still needs
the 0.8 s hold. SMTP/Telegram delivery and OS multi-viewport/multi-monitor
windows are not implemented.
Workspace adds a read-only UTC Schedule view plus Options presets persisted in
`ui_prefs.ini`. S17 Copier, S18 Remote, S19 Clicker and S23 Alerts are not
included. The CLI `hft_backtest <config.json> <file_or_dir> ...` replays
TFW1 `.tfx` archives and S20 per-provider `.ticks` traces (or a directory of
them); provider traces are merged on the host receive clock. It simulates
momentum/meanrev one-leg books plus `twoleg`, `oneleghidden` and S14
`multileg` pairs with the same latency/slippage/fee model and writes a
per-leg trade CSV.
The engine never blocks on the UI; a UI crash has zero trading impact.

## Roadmap status (28-item plan)

| # | Item | Status |
|---|---|---|
| 1 | EA order timeout/reaper | DONE — OrderReaper wired (Probe->AssumeNoFill) |
| 2 | Startup journal + reconcile | DONE — journal + AUDIT adopt/close/drop gate |
| 3 | AUDIT ticket list | DONE — POS/AUDITEND ticket lines (EA + parser) |
| 4 | ONNX + feature store + benchmark | DONE — FeatureStore O(1) + <2us budget test; load_model() runs `.onnx` through ONNX Runtime when built `-DHFT_ENABLE_ONNX=ON` (linear weights extracted from the graph), otherwise falls back to sibling `.json` |
| 5 | Smart order router | DONE — SmartOrderRouter (price+RTT+reject score, 60/40 split), entry routing + ticket→venue close mapping |
| 6 | 10+ simultaneous strategies | DONE — 10 strategy classes/families: momentum, meanrev, ml_alpha, twoleg spread, breakout, imbalance, lead-lag, range-fade, microprice-reversion, vwap-reversion; 10-family scheduler test + 12-engine priority stress |
| 7 | L2/L3 book, microprice, delta encoding | DONE — FIX 35=W depth groups (269/270/271/279) parsed into per-key OrderBook, top-of-book replaced by book, microprice+imbalance on TickData, `use_microprice` switches momentum/twoleg scoring |
| 8 | Co-location/VPS | OUT OF SCOPE — operational provisioning (docs/colocation.md is a decision matrix only) |
| 9 | DPDK bare-metal/hugepages/timestamps | DONE (software) — af_packet verified; `dpdk_eal_args` override + lcore/socket/hugepage preflight logging; physical NIC & hardware timestamping are ops/bare-metal, out of scope |
| 10 | UDP multicast | DONE — UdpSource group join (IP_ADD_MEMBERSHIP) + fast_udp_group/slow_udp_group |
| 11 | Multi-account scheduler | DONE — AccountFanout follower EA ports × multipliers with per-account ticket translation; follower AUDIT now logs orphan positions (never auto-adopts) |
| 12 | State persistence & supervisor | DONE — position+order journals, heartbeat file, tools/run_supervisor.ps1 (restart, log rotation, heartbeat staleness) |
| 13 | Limit/stop/post-only/iceberg/TWAP/VWAP | DONE — limit/stop/post-only wire + EA pending orders & cancel-on-watchdog; TWAP/VWAP planner + live child-order slicing (algo_execution/algo_slices/algo_interval_ms/algo_min_qty_micro) |
| 14 | Full risk suite (VaR/DD/credit/slip/TCA) | DONE — drawdown breaker, vol filter, credit cap, leverage margin cap, unrealized MTM, slippage/TCA + VaR99 gauges |
| 15 | Multi-venue 5+ with scoring | DONE — extra_ea_ports/extra_feed_ports (venues 4,5,...) + SOR venue scoring |
| 16 | MiFID II (best-ex/RTS/audit chain) | DONE — ComplianceLog SHA-256 hash chain + ECDSA P-256 signed anchor ledger (`--anchor-keygen/--verify-anchor/--anchor-head`), hft_compliance exporter (RTS-style CSV + best-ex), surveillance, clock guard gate/alert, retention; XML ARM submission + LEI registry still external |
| 17 | Security hardening | DONE — loopback EA/metrics, bearer + EA token (constant-time compare + report rate limit), tick log AES-256-CTR/HMAC (DPAPI key). TLS on EA N/A: MQL5 sockets cannot TLS; compensating controls documented |
| 18 | CI/CD | DONE — .github/workflows/ci.yml (Win MSVC + Linux, ASan/UBSan, coverage, chaos, fuzz) |
| 19 | Coverage gate + sanitizers | DONE — HFT_SANITIZE/HFT_COVERAGE + `tools/coverage_gate.py` (CI floor 60% against a measured 66.7% line-coverage baseline on 2026-12-03 via `tools/measure_coverage.py`; ratchet toward 95 as tests grow) |
| 20 | Chaos/fault injection | DONE — tools/chaos_test.py: lost REPORT → watchdog probe/no-fill (CI job) |
| 21 | Tick archive reader | DONE — `tools/read_tfx.cpp` (`hft_read_tfx`): TFW1/TFWE v2 → CSV, per-record HMAC verification |
| 22 | Latency benchmarks vs KPI | DONE — `hft_bench` (host-dependent: parse 24ns, lots 33ns, strategy 40ns, risk 230ns, EA order 510ns; all CPU KPIs within budget) |
| 23 | Real backtester over `ticks/*.tfx` | DONE — `hft_backtest` replays TFW1 plus S20 per-provider `.ticks` (merged on the host receive clock); momentum/meanrev one-leg and `twoleg`/`oneleghidden`/`multileg` pairs with S21 per-venue execution models (`backtest.venue<ID>.*` open/close latency, bounded deterministic slip, zero-slip %, fee, commission; global fallback), per-leg CSV and JSON summary |
| 24 | Synthetic tick generator | DONE — `tools/make_ticks.py` (TFW1, 2 venues + lag) |
| 25 | Fuzz FIX parser/parse_px | DONE — fuzz/fuzz_fix.cpp libFuzzer + corpus; hostile-input corpus test in roadmap suite |
| 26 | README current | DONE |
| 27 | Runbook + architecture docs | DONE |
| 28 | §6 residual-risk fixes | DONE — pair journal/recovery, follower audit warnings, resting-order sweep, signed anchor, FIX gap re-subscribe, algo plan journal, venue-stat persistence, OrderBook depth template, TFX reader, report rate limit, clock gate/alert. Deployment gates now have machinery: `onnx-backend` CI job compiles the `HFT_ENABLE_ONNX` branch, the coverage floor is 60% against a measured 66.7% baseline (`tools/measure_coverage.py`), and every venue promotion needs a completed `docs/venue-cert/<venue>.md` record |

**Scope note:** operational provisioning (FPGA firmware, co-location
contracts/fiber, UPS/redundant power, DR site, SOC 2, MiFID reporting
infrastructure, VPS provisioning, physical NIC/hardware timestamping) is OUT
OF SCOPE for this repository and its roadmap; those items are
deployment/business tasks, not code deliverables.

**Deployment gates (machinery in place, activation is ops):**
- *ONNX backend*: the `onnx-backend` CI job downloads ONNX Runtime, configures
  with `-DHFT_ENABLE_ONNX=ON`, fails if the runtime is not found (no silent
  JSON fallback), then builds and runs the suite.
- *Coverage*: CI floor is 60% against a measured 66.7% baseline; raise the
  number in `.github/workflows/ci.yml` and `tools/coverage_gate.py` as tests
  land.
- *Venue certification*: a promotion from `template` to `native` requires a
  filled `docs/venue-cert/<venue>.md` (six staged gates with exit codes and
  residual risks), not just a passing manual run.

Tracks keep commits local until each stage completes; push policy is
user-controlled.
