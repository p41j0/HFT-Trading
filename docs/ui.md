# hft_ui — Desktop UI (UI-P0 + UI-P1/P2 workspace)

Dear ImGui (docking branch) + Win32/DX11, C++20. CMake target `hft_ui`
(`apps/ui/main_ui.cpp`), links `hft_core` (UiBridge reader + connections store
+ UiMeta/UiSchedule/UiTrade readers) and `imgui` (vendored under
`third_party/imgui`).
Windows-only; Linux runs headless without a bridge.

The UI is an operator workstation for a trading engine that keeps running
without it. UI-P0 is the safety/correctness batch: no fake identity, no fake
zeroes, no one-click flatten, deterministic control of which window can
command the engine, and enough feed/guard diagnostics to understand a
standstill without reading logs. UI-P1 adds a per-processor workspace
(Overview / Chart / Orders / Discovery / Log / Debug / Feed / Settings) and a
fill-level Orders journal; the rest of UI-P1/P2 adds the read-only UTC
**Schedule** view, persistent **Options** presets and an
**isolated Backtester** launcher. UI-P2 adds the F1 operator checklist,
Ctrl+K navigation-only command palette, 100/125/150% runtime font scaling,
high-contrast/compact appearance, sound-on-alert, detached
Chart/Orders windows and saved window layout. Connections holds named
MT5/cTrade profiles and START TRADING; every command path stays in
Processors: one controller, arm-to-confirm, no duplicate flatten.

S17 Copier, S18 Remote, S19 Clicker and S23 Alerts are intentionally **not**
part of this UI and have no hidden screen or command path.

## Layout map

```
+-----------------------------------------------------------------------------+
| [DEMO] hft-platform  cfix demo.cfixapi.com acct 10139618  ( ) ENGINE LIVE   |
|                                                  bridge 41ms  20:41:02 UTC |
+-----------------------------------------------------------------------------+
| Dashboard | Processors | Connections | Strategy Trading | Orders/Audit | Backtester | Workspace | Options |
+-----------------------------------------------------------------------------+
| ALL SYSTEMS NOMINAL                                                         |
+-----------------------------------------------------------------------------+
| Content (per tab)                                                           |
|  Dashboard: metric strip, DATAFEED ANALYSE, positions, latency chart        |
|  Processors: engine table + selection, DATAFEED ANALYSE, PROTECTION,        |
|              Pause/Resume entries, START/STOP, FLATTEN engine, FLATTEN ALL  |
|  Connections: MT5/MT4/cTrade account profiles, catalogue, connectors        |
|  Strategy Trading: OneLeg/TwoLeg submenus, symbol per leg, START/STOP       |
|  Orders / Audit: newest-first trail, engine/kind/text filters, hold, copy,  |
|                  CSV export, clear view                                     |
|  Backtester: isolated runner, trace/model inputs, report views, compare    |
|  Workspace: processor rail + Overview/Chart/Orders/Discovery/Log/Debug/    |
|             Feed/Settings/Schedule                                          |
|  Options: layout presets, startup/chart defaults, role                      |
+-----------------------------------------------------------------------------+
| CPU 12%  MEM 8%  DISK 28%  |  DEMO cfix  |  engine XAUUSDs/A  |  PID 12345    |
| bridge 123ms  |  FAST 80ms / SLOW 120ms  |  signals 42  |  orders 7  |  UTC |
+-----------------------------------------------------------------------------+
```

The alert strip sits between the nav and the content so it never covers a tab.
It shows at most three items, highest risk first; the Processors tab has the
complete guard list.

## Tokens (OLED dark profile)

| Token | Value |
|---|---|
| background | #020617 |
| primary/panels | #0F172A |
| secondary/headers | #1E293B |
| card | #0E1223 |
| muted | #1A1E2F |
| muted-foreground | #94A3B8 |
| foreground | #F8FAFC |
| accent (running/positive) | #22C55E |
| destructive | #EF4444 |
| border | #334155 |
| warn (target line) | #E6B800 |
| warn foreground | #F59E0B |
| idle/stopped | #64748B |
| danger solid (confirm) | #DC2626, hover #B91C1C |
| info / replay | #38BDF8 |
| focus ring | #FFFFFF 2px |

Color is never the only signal: every state also has a glyph, text or shape
(pill dot + ring, `[OBSERVER]`, `FRESH/STALE/NEVER`, `SAFE/PAUSED`).

Fonts: **JetBrains Mono bundled** at `assets/fonts/JetBrainsMono-Regular.ttf`
(numerics; Consolas fallback when the file is missing) + Segoe UI labels.
The build copies `assets/` next to `hft_ui.exe`, so starting it from the exe
directory or from the repo root both find the font; any other CWD falls back
to Consolas. Prices/lots render from engine integers (fixed-point fidelity;
never float-formatted money).

## Environment identity

The native window title and the in-app title carry the environment:

- `DEMO` — yellow; demo/replay venues.
- `LIVE` — red; a non-demo cFIX/hftfeed host. Red for "real money", not for
  "healthy", so it cannot be confused with ENGINE LIVE (green).
- `REPLAY` — blue; replay fixtures.
- `CUSTOM` / `META OFF` / `STALE` — muted; unknown mode, engine publishing
  bridge v2 only (no meta v1 mapping), or meta present but older than 2 s.

The title also shows `mode`, `host`, `acct <cfix_username>` and the role:
`hft_ui - DEMO - 10139618 [OBSERVER]` window title, plus the in-app line
`DEMO hft-platform cfix demo.cfixapi.com acct 10139618`. Hover `hft-platform`
for the UI build date/time, engine build date/time, mode/host/account.

META OFF is not an error: it means the engine publishes bridge v2 only and no
meta v1 mapping is available to this UI. In that state the UI **does not invent
zeros** for feeds or guards; it hides those panels and shows a single
explanatory line.

## Tabs

### Dashboard

- Metric strip: consumed/pushed ticks, orders/fills/rejects, feed latency
  avg/max, READY/NOT READY pill and entries ENABLED/GATED.
- **DATAFEED ANALYSE** (metadata engine only). One row per leg of the selected
  engine (normal: FAST/SLOW; twoleg hedge: LEG A/LEG B): source label,
  bid, ask, spread points, last-tick age, TPS, and a state pill:
  - `FRESH` — a tick within `stale_limit_sec`;
  - `STALE` — a tick exists but is older than the limit;
  - `NEVER` — no tick yet.
  TPS is shown only for a tick received within the last 1 s (a stopped feed must
  not keep advertising its old rate); otherwise `-`.
- Positions table per symbol slot: signed lots (`0.02 lot`, not "2 micro"),
  orders/fills/rejects/closes, realized P&L colored with sign (`+$1.67` /
  `-$0.26`). Fixed-height table so the latency chart below stays visible.
- Tick-to-trade latency chart: 60 s window, pause/resume, wheel zoom, reset,
  dashed combined-target line, text readout always visible, "collecting"
  empty state instead of flat zero.

### Processors

- **Engine table** (one row per live engine): name (`XAUUSDs/A`), strategy,
  state (`RUNNING` green / `PAUSED` amber / `GUARDED` red / `STOPPED` idle /
  `IDLE`), net lots, realized $, signals, orders, fills/closes, gap in points.
  Click a row to select it for the controls.
- **DATAFEED ANALYSE** for the selected engine (same two rows as Dashboard).
- **PROTECTION**:
  - `Execution Control SAFE | PAUSED - RESTART REQUIRED` with above/total and
    consecutive/limit counters;
  - `Slippage Control SAFE | PAUSED - RESTART REQUIRED` with the same counters;
  - order spacing remaining in ms and open positions.
  These mirror the engine guards exactly; the UI does not invent thresholds.
- Controls:
  - **Pause / Resume entries** — global entry gate; label is engine truth
    (`meta.entries_paused`) whenever metadata is present. All exits keep
    running; pending TWAP/VWAP child plans are cancelled by the engine.
  - **START / STOP processor** — selected engine only. STOP gates new entries;
    exits keep running.
  - **FLATTEN PAIR <symbol> (n)** — twoleg hedge selected: the engine expands
    the target to the sibling leg of the same symbol so both legs close
    together; a single leg is never flattened (that would be naked).
  - **FLATTEN <engine> (n)** — oneleg/ML/other selected engine only.
  - **FLATTEN ALL (n)** — all tickets on every engine, with red arm state.
  - The danger group is separated from Pause/Resume and START/STOP by a rule
    and an `EMERGENCY CLOSE` heading, so a routine click cannot arm it.
  - Arming is hold-to-confirm: press and hold the arm button for 0.8 s, then
    press and hold the `CONFIRM ...` button for 0.8 s. A quick click on either
    step is ignored. The arm expires after 5 s, **Esc** cancels, leaving the
    tab cancels, and a confirm press within 0.5 s of arming is ignored.
  - The per-tab `Flatten tab` control in the v3 workspace uses the same 0.8 s
    hold and 5 s arm; it queues `UiInstanceCmdFlattenV3` for that tab only.
  - On a v2-only engine (no metadata) the per-engine flatten is disabled
    (FLATTEN ALL remains the only actionable control), because v2 cannot
    identify which engine a targeted command would hit.
- **Observer mode**: only one hft_ui per namespace may send commands. A second
  instance opens read-only, shows an `OBSERVER` tag in the title bar and the
  alert strip, disables every control and Connections editing. Close the
  controlling UI, then restart the observer to take control (an already-open
  observer never auto-promotes).

### Strategy tabs (S3 / bridge v3)

The Processors tab also renders the additive `hft_ui_bridge_v3` snapshot. It is
independent of the frozen v2 and meta v1 layouts: an older engine shows
"V3 tab bridge not available" and the rest of Processors keeps working, while an
older UI simply ignores the v3 mapping.

- **Summary**: tab count / `max_instances`, session P&L in account currency and
  points, and estimated account equity (configured sizing baseline plus session
  P&L). Equity is prefixed `~` and carries a tooltip: the broker remains the
  account-equity source of truth.
- **Table**: status light plus text (`RUNNING` green / `PAUSED` amber /
  `STOPPED` idle, always color AND text), tab, strategy, symbol, execution
  venue, signals, orders, fills/closes, realized and floating points, session
  currency P&L, mark. Hover the tab name for the full `.preset` path.
- **Selected tab**: exact counters and P&L, `scheduler global` or a named profile, schedule state,
  and the next schedule change in that tab's zone.
- **Lifecycle buttons** target the selected tab only: Start (from stopped),
  Pause (running), Resume (paused), Stop (running or paused). Exits and recovery
  keep running in every state.
- **Save preset** writes the canonical `<preset_dir>/<instance>.preset` through
  the engine's validated temp-file + readback + rename path.
- **Load preset** is enabled only for a stopped, non-pair tab; the file name is
  relative to `preset_dir`. The engine still refuses a load when the tab is not
  stopped, has an open position or in-flight order, has fill/close/P&L history,
  names another tab/symbol/strategy, or belongs to pair/hidden state.
- **Clone** creates a new tab from the selected preset and always starts it
  **STOPPED**; pair tabs and the `max_instances` cap are refused by the engine.
- **Flatten tab** uses the same 5 s arm / 0.5 s debounce as the other destructive
  buttons; a pair/hidden/multileg tab expands to its hedge scope.
- A stale v3 snapshot disables the tab buttons but leaves the read-only table
  visible. Observer mode never sends tab commands.

### Workspace (UI-P1/P2)

Read-only diagnostic workspace for one selected processor. It **never sends an
order**; START/STOP, pause/resume and armed flatten remain in Processors so
there is still exactly one control path.

- **Rail** — one row per engine: state dot plus text
  (`RUNNING` / `PAUSED` / `GUARDED` / `STOPPED` / `STALE`), symbol/strategy,
  net lots, realized P&L, open positions and signals. Click it to select;
  selection is shared with Processors.
- **Overview** — KPI strip (net, realized, open, signals, orders, fills,
  closes, gap), account strip (estimated equity, session P&L and the
  start/balance reference derived from `hft_ui_bridge_v3`), **DATAFEED
  ANALYSE** per provider (colour per feed, source, LOGON/DOWN, SUBSCRIBED,
  bid, ask, spread now/average over the selected sample window, last-tick age,
  TPS now/UI-observed peak, engine net lot), guard state, and the latest
  seven audit lines for that engine. Averages/peaks are UI observations; the
  account strip says `v3 off` instead of inventing values.
- **Chart** — fixed-point price panel (fast and slow bid) and gap panel
  (fast minus slow, points) with the strategy MIN OPEN threshold and the
  TwoLeg combined CLOSE target as dashed levels, plus entry/exit/pair/revert
  markers (`E` / `X` / `P` / `R`) from the UI audit ring. 30/60/120 s window,
  **Hold**, **Reset** and **SAVE TRACE** (a 10 Hz UI CSV under
  `%LOCALAPPDATA%\hft-platform\traces`; the engine S20 trace is separate).
- **Orders** — confirmed closes from the additive `hft_ui_trades_v1`
  mapping: time, side, lots, entry/exit/requested price, entry/exit adverse
  slippage, Execution/Execution2 ms (entry/close fill), hold, P&L points and
  account currency, gap and reason. Header shows sample count, win rate and
  P50/P95 for Execution, Execution2 and hold; filter and **EXPORT CSV** write
  under `%LOCALAPPDATA%\hft-platform`. Older engines fall back to the
  audit-derived lifecycle (newest 250) and say so instead of showing zeros.
- **Discovery** — trades discovery from the same confirmed-close journal:
  hold-duration buckets (`< 100 ms` through `>= 30 s`), share under 100 ms
  and under 1 s, zero-slip share (entry and exit adverse slip both 0), win
  rate and average points/currency per bucket, plus **EXPORT CSV**. A
  read-only **SESSION SUMMARY** reader parses the engine's S20
  `summary_trades.csv` (13 columns) from the trace directory and shows the
  row for the selected engine.
- **Feed** — provider speed compare for the selected engine: provider A =
  fast, provider B = slow, signed skew timeline, absolute lead p50/p95,
  A-ahead/B-ahead counts, 13-bin histogram and **EXPORT SKEW CSV**. One
  sample is taken whenever either newest tick stamp changes; it is a
  receive-clock skew sample, not a matched update pair. **READ
  summary_feed.csv** shows the engine-side session averages.
- **Log** — engine and global system events, newest 300, with an
  **All engines** switch and the shared text filter.
- **Debug** — raw bridge values (namespace/role, snapshot/meta age, build,
  PID, mode/env/account, point, engine counters and guards, both feed records,
  symbol book, plus UI-only `ui cpu work` and `ui frame interval / fps`
  measured in this process and never published to the bridge) and a paused
  **PER-TICK GATE MATRIX** with fast/slow bid-ask,
  mid shift, buy/sell gap, strategy threshold, spread, TPS, tick age,
  entries-enabled/paused, execution/slippage guards and final PASS/BLOCK.
  **EXPORT CSV** writes the captured tick, not a synthetic one. No passwords
  or secrets.
- **Settings** — chart window/hold/reset, processor identity and a link back
  to Processors.
- **Schedule** — S20/S22 view from the optional `hft_ui_schedule_v1` and
  `hft_ui_schedule_v2` mappings: engine-wide state (`OPEN` / `CLOSED` /
  `NEWS BLACKOUT` / `HOLIDAY` / `DISABLED`), per-profile window,
  timezone, weekday mask, holiday dates, linked-tab count, and the next
  boundary with countdown. The **live editor** can apply a process-memory
  window/holiday override or assign a processor link; it never writes repo
  config. If the mappings are absent it says `SCHEDULE MAPPING OFF` and never
  assumes entries are open.

If meta v1 is absent, the rail and workspace show an explanation and leave the
commands in Processors. An observer UI is read-only here as everywhere.

### Schedule semantics (S20/S22, engine)

Keys (disabled by default; an enabled malformed schedule exits `2`):

```json
"schedule_enabled": false,
"schedule_start_utc": "07:00",
"schedule_end_utc": "20:00",
"schedule_days": "Mon,Tue,Wed,Thu,Fri",
"schedule_timezone": "UTC",
"schedule_news_blackouts": "2026-11-27T13:30:00Z/2026-11-27T14:30:00Z",
"schedule_holidays": "12-25;2027-01-01",
"schedule_close_all": false
```

- `schedule_start_utc`/`end_utc` are **wall-clock minutes in
  `schedule_timezone`** (`UTC` default, `America/New_York` or
  `Europe/London`), with DST applied automatically. `start` inclusive,
  `end` exclusive.
- `schedule_days` accepts `Mon..Sun`, `1..7`, CSV, ranges (`1-5`, `Mon-Fri`),
  `*` (all days) and empty (Mon-Fri). Bit 0 = Monday.
- Overnight windows belong to the **start day**: `Fri 22:00 -> 02:00`
  covers Saturday 00:00-02:00.
- `start == end` means all day on the allowed days.
- `schedule_holidays` accepts `YYYY-MM-DD` one-off dates and `MM-DD`
  annual dates (`;`/`,`/space). A matched local date is `HOLIDAY` for the
  whole day, regardless of the weekday mask.
- News blackout windows stay absolute UTC `START/END` windows separated by `;`,
  max 16; they override an open window and also override `HOLIDAY`.
- `CLOSED`, `HOLIDAY` and `NEWS BLACKOUT` gate **new entries only**. Exits,
  TP/SL, holding-time policies, reaper and watchdog keep running. A disabled
  schedule is always open.
- `schedule_close_all`: `true` adds the WP7 **Close All** action: on entering
  `CLOSED`/`NEWS BLACKOUT`/`HOLIDAY`, every open ticket linked to that
  profile is flattened once (reason `schedule close all [profile]`).
  Default `false`; entries are still blocked either way.
- Named profiles: `schedule_profiles: "asia,london"` (max 8 including the
  built-in `global`) plus `schedule.asia.enabled`, `.start_utc`, `.end_utc`,
  `.days`, `.timezone`, `.holidays`, `.news_blackouts`, `.close_all`. A
  processor tab links through its preset `scheduler` field. Unknown links are
  dropped/blocked fail-closed, never treated as open.
- Transitions are printed (`SCHEDULE ...`) and sent once to the audit ring
  with engine `scheduler` / `scheduler:<profile>`; diagnostics publish at
  1 Hz on `hft_ui_schedule_v1_<namespace>` (global gate) and
  `hft_ui_schedule_v2_<namespace>` (profiles). Old engines simply lack v2.
- The **live editor** writes validated commands to the additive
  `hft_ui_schedule_edit_v1_<namespace>` ring owned by the engine. Overrides
  live in engine process memory only; restarting restores the config files.
  A link assignment persists only when that tab already has a preset file and
  preset autosave is on. Observers cannot send commands.
- `--check-config` prints the effective window/state, timezone, holiday count
  and `close_all=on|off` per profile.


### Emergency reconciler (S7, engine, EA venues)

`emergency_reconciler_sec` (default `5`, `0` = off) is the period of the
broker-book check. After startup recovery has finished, the engine asks the
terminal for `POS`/`AUDITEND` on one symbol per period (round-robin) and
compares it with the report-driven `PositionKeeper` book:

- a ticket in the book but not at the broker, a volume/side difference or an
  unknown broker ticket counts as a mismatch;
- before declaring one, the engine requires an idle moment: no algorithm
  plan, hedge pair, resting order, reaper probe, close in flight or pending
  report, and the EA executor must be connected. This removes ordinary
  entry/exit races and closed-market staleness from the comparison;
- a snapshot requested before a REPORT (or one that arrives too late) is
  discarded, never acted on;
- on a mismatch every ticket in the snapshot is closed through the executor,
  the engine book/journal/pair state is reset, the audit ring records
  `EMERGENCY broker mismatch - flat, entries paused`, and new entries stay
  gated for `emergency_resume_sec` (default `60`). Exits and risk management
  for other symbols keep running;
- account fan-out mode disables the reconciler (the follower books cannot be
  compared with the primary terminal). `--check-config` prints
  `emergency : reconcile=... resume=...`.

Read the console lines `EMERGENCY missing/volume/side/unknown ...` as the
reason the flat was triggered; they are not orders.

### Options (S21)

UI-only preferences, persisted outside the repo at
`%LOCALAPPDATA%\hft-platform\ui_prefs.ini` (never passwords or engine config):

- presets **Trade** (Processors, 30 s), **Analyse** (Workspace Chart, 120 s)
  and **Debug** (Workspace Debug, 60 s);
- default tab on launch and default Workspace view (the default-tab index is
  migrated once from the earlier 7-tab layout via `tabs_v2=1`, so an old value
  opens the intended tab instead of the adjacent one);
- chart window and chart Hold;
- **Appearance / accessibility**: font scale **100 / 125 / 150%** (atlas
  rebuilt at the next frame boundary, never mid-submit), **high contrast**
  (brighter disabled text/borders and yellow focus ring) and **compact
  density** (tighter item spacing);
- keyboard shortcuts enable switch and sound-on-alert;
- **detached Chart** and **detached Orders** read-only top-level windows.

`Save preferences` writes the UI-only file; `Reload` reads it back and jumps to
the stored tab/view. `RESET WINDOW LAYOUT` removes
`hft_ui_layout.ini`; the reset applies at the next UI launch. Window positions
for the detached panels and the Help window are saved separately in that
layout file. Options also shows the engine identity block read-only
(namespace, role, PID, build, mode/env, account/host, ready/entries, point,
stale limit).

Keyboard controls live in the shortcut block, not in Options:

- **F1** toggles Help (operator checklist, glossary, hotkeys); **Ctrl+K**
  toggles the command palette; **Esc** cancels an armed flatten consequence
  and closes the palette/Help.
- The palette is **navigation and UI toggles only** — no orders. Type to
  filter, Up/Down to select, Enter to run. Opening it resets the query.
- **F5** START/STOP is accepted only while Processors is the visible tab,
  metadata is fresh and the selected engine has a non-empty name.
- **Ctrl+Shift+F** only *arms* FLATTEN ALL when the visible Processors snapshot
  has at least one open position; the same 5 s arm, 0.8 s press-and-hold and
  visible confirmation still apply.
- With keyboard shortcuts disabled, F1/Ctrl+K/F5/Ctrl+Shift+F are inert;
  **Esc** still cancels an armed flatten/arm and closes an already-open
  palette/Help.
- **Sound on alert** emits one `MessageBeep` at most every 5 s while the first
  alert is warning/danger, and only in the controller (never the observer).
  Informational `META OFF` does not beep.
- The first run (no prefs file or `onboarding_seen=0`) opens Help and shows
  the live checklist; **MARK CHECKLIST SEEN** persists the flag.

### Connections

Profile manager for account connections. The engine launcher lives in the
separate **Strategy Trading** tab.

- Sub-tabs: `MT5`, `cTrade`, `MT4`, `Catalogue (S1)`, `FIX 4.4 - postponed`,
  `Feed`. (There is no separate `Connectors` tab; each sub-tab shows its own
  read-only connector registry.)
- `+` creates a draft. **Save** writes it, **Delete** removes it after
  confirmation. Delete is disabled for a draft that was never saved.
- MT5: Profile name, Feeder port (MqlPriceFeeder), Executor port
  (MqlTradeExecutor), Login, Password, Server. The EA bridge uses the two
  ports; login/password/server are terminal reference fields and are never
  sent to the engine.
- MT4: the same form and semantics as MT5 (`profiles\mt4\`), defaults
  feeder 20004 / executor 21004. An MT4 profile selectable for START uses the
  same EA bridge. Demo acceptance covered attach, quote, fill, `PROTECT`, STOP
  with open tickets, partial close (including the hedging remainder ticket),
  pending expiry, and both `PROTECT` acceptance and broker rejection reported
  back to the engine.
- cTrade (the cFIX quote session): Profile name, Host name, Port,
  Password, SenderCompID, TargetCompID, SenderSubID. Username (553) stays
  in `cfix_username` in the engine config; the port is the plain-TCP quote
  port (demo cFIX 5201).
- **Catalogue (S1)** is a credential-free inventory of endpoints. A
  **Find endpoints** panel at the top of the tab drives every discovery source:
  - `MT5` / `MT4`: scan a `servers.dat` / `servers.ini` / `.srv` export with the
    bounded (8 MiB) fail-closed parser; the leaf-name gate refuses
    account/login/password/secret/token/credential stores.
  - `cTrader`: `discover_from_registry(Fix)` lists cFIX / cTrader FIX endpoints
    (`icmarkets_cfix`, `ctrader_fix`). `FIX 4.4`: lists `generic_fix44`,
    `hftfeed_fix44` and the FIX venue templates. Registry rows carry no host
    (they are source-only candidates) and deferred rows are skipped.
  - `Feed`: `UDP` scans local loopback UDP/TCP listeners; `Replay` scans a
    ticks directory (`.tfx`/`.ticks`); `DPDK` only explains its config keys (no
    NIC enumeration in the UI).
  - Discovery **only upserts catalogue rows** (`ConnectionKind::CTrader` /
    `Feed` for the non-terminal sources) and persists the catalogue; it never
    writes engine config and opens no broker session.
  - The INI path understands sections plus `server`/`servers` (CSV), `host`,
    `port`, the MT4 `Server<i>=/Address<i>=/Trade<i>=` triple and
    `trade`/`trade_discovery`; the binary path extracts host-shaped ASCII and
    UTF-16LE runs and server labels. A source with no recognizable strings
    yields 0 rows; the MT4 terminal's encoded `servers.ini` fails closed.
  - Rows show a route/readiness state, kind, server label, `host:port`, source,
    explicit Trades Discovery hint, session latency and a bounded note.
    **Check** validates a matching saved profile offline (ports, host, comp
    IDs, password presence) and always lists live terminal/FIX logon and
    Trades Discovery as deferred; **Ping** is an explicit TCP connect with no
    payload and no protocol handshake.
  - Filters: text over server/host/source/note, kind checkboxes, trade-hint only
    and reachable only; sort by name or measured latency (reachable first,
    unknown last). Failed probes clear the row latency; latency is never
    persisted.
  - **Add / upsert**, **Update selected** and **Delete selected** (confirmation)
    edit only routing metadata. The note field rejects credential-like text.
  - **Use selected** prefills the MT5 form (server, and the name only when it
    is still blank) or the cTrade form (host, port; TLS only for the known
    5201/5211 cFIX pair). It refuses when the editor has unsaved input, so
    ports, login, comp IDs and passwords are never overwritten.
  - **Ping local EA** probes the saved MT5 profiles' feeder/executor ports on
    `127.0.0.1` only. The catalogue is stored outside the repo at
    `%LOCALAPPDATA%\hft-platform\connection_catalogue.txt`; it contains no
    account, login, password, token or DPAPI value.
  - The saved MT5/MT4/cTrade lists share a case-insensitive name filter.
- **Connector registry (per sub-tab)** is an offline, read-only reference, not a
  separate launcher tab. Each connector sub-tab shows a "Connector registry"
  panel for its family: MT5 (`Ea`/`Mt5Ea`), MT4 (`Ea`/`Mt4Ea`), cTrade
  (`CTrader` Open API + `Fix`/`CFix`+`CTraderFix`), FIX 4.4 (`Fix`/`Fix44`+
  `Fix`), Feed (`NativeFeed` + `Replay`). It covers all 41 WP7 connector pages
  plus the native adapters and labels each row `native` / `template` /
  `catalogued`; `deferred` (remote relay) rows are hidden. The panel lists
  venue, id, protocol, maturity and whether a session template ships.
  - The offline routing-template editor (protocol/flow/source form, **Validate**
    `READY`/`BLOCKED`, **Render template**, **Copy**) still exists in the code
    base but is not exposed as a top-level tab in this build; the per-sub-tab
    panels are informational (read-only). Nothing is written to disk, no profile
    is created and no socket is opened.
  - Credential inputs (where the editor is reachable) are environment-variable
    NAMES only; values are never requested. The `template` label is honest
    breadth, not live parity: no venue logon, quote subscription, order, Trades
    Discovery check or certification is performed here. The native labels map to
    the existing engine connectors (`cfix`, `ctrader`, `fix`, `ea`, `udp`,
    `dpdk`, `replay`).
- FIX 4.4: the requested form is visible read-only (Profile name, Host,
  Port, Transport, Protocol, SenderCompID, TargetCompID, SenderSubID,
  TargetSubID, Username, Password, HeartBtInt); Save/Delete are disabled.
  The section is **postponed**: nothing is stored or launched. The FIX 4.4
  registry panel (Fix family) appears beneath the form.
- **Feed**: a read-only viewer of market-data sources. It never edits config.
  `UDP listeners` lists local loopback UDP/TCP listeners
  (`list_local_listeners`); `Replay directory` scans a ticks directory for
  `.tfx`/`.ticks` (`scan_replay_dir`); `DPDK` explains its config keys and does
  no NIC enumeration. NativeFeed and Replay registry rows are shown read-only.
- Passwords are masked. A field shows `stored (DPAPI, masked)` or
  `empty - not stored on this PC`; **Clear** removes the in-memory value and
  the next Save removes it from disk.
- Profiles are keyed by name. Save validates a portable 1-64 character file
  name and rejects reserved Windows characters/devices. The saved names are
  listed on the right (`SAVED MT5`, `SAVED cTRADE`) behind a shared
  case-insensitive name filter, and clicking one loads it.
- **Test ports** reads the Windows IPv4 listener table and reports whether a
  local listener owns the entered feeder/executor ports. It never opens a
  socket to an EA port (that would look like a second EA). `LISTENING` proves a local
  listener, not that MT5 attached this profile; AUDIT remains the attach proof.
- **Test TCP** resolves the cTrade host and performs one 600 ms plain-TCP
  connect. It sends no bytes, reads no password and does not claim TLS or FIX
  logon. A server that accepts TCP but closes immediately still reports
  reachable; the engine log is the protocol-level truth.
- Saving or deleting a profile while an engine is live sets **RESTART
  REQUIRED** on the Connections tab. The banner tells the UI-launched case to
  stop the child and press START TRADING again, and the engine-first case to
  restart `hft_mvp` manually and re-attach. The marker clears on a successful
  START or when no engine is live; it is not persisted across a UI restart.
- Launching, symbol selection and STOP live in the **Strategy Trading** tab
  (next section). Connections owns accounts only.
- Store: `%LOCALAPPDATA%\hft-platform\profiles\mt5\<name>.json`,
  `...\mt4\<name>.json` and `...\ctrade\<name>.json`, outside the repo.
  Password fields are DPAPI-encrypted (current Windows user). UI preferences
  contain names only, never secrets.
- Closing the UI detaches; the child engine keeps running.

### Strategy Trading

The only engine launcher. Sub-tabs `OneLeg` and `TwoLeg` select the topology;
switching a sub-tab rewrites the persisted `strategy` value, so Connections
never has to carry a trading mode.

- **OneLeg**: cTrade quote profile + one EA executor (MT5 or MT4). **TwoLeg**:
  two EA executors, broker A and broker B; cTrade is not used. The executor
  dropdown lists both stores as `MT5 / <name>` and `MT4 / <name>`; TwoLeg
  rejects two identical `(store, name)` pairs.
- **Config symbol**: read-only line above the leg table, showing the selected
  config's `symbols` entry (the first when unset). It selects the pair's
  economy (`engines`, venues, contract size) and is config-owned. The venue
  spelling is the per-leg field below, not this line.
- **Symbol per leg**, in the column immediately right of the account profile.
  It is the name the broker terminal/chart actually quotes, and the dropdown
  lists only the terminal's own Market Watch answer (`TERMINAL (n)`, e.g.
  `XAUUSDs`, `AUDUSD.ecn`, `EURUSD.p`). The config `symbols` list is never
  offered as a venue suggestion: brokers spell the same instrument
  differently, so a canonical config string can point orders at the wrong
  chart. When no engine has answered for that venue, the dropdown shows
  `TERMINAL LIST UNAVAILABLE` and a manual field beside it is the explicit
  fallback. The last answer is cached in
  `%LOCALAPPDATA%\hft-platform\symbol_cache.txt` and labeled
  `LAST SEEN (n) - engine offline` when the UI runs without the engine.
  A chosen name must be 1..11 chars of `[A-Za-z0-9._#-]` (the `char[12]` wire
  field) and must exist in the terminal list, otherwise START is blocked.
  The engine maps the A/B feeders `venue -> strategy` at ingest, sends the
  venue name in `AUDIT|`, `SPEC|` and the `ORDER|` symbol field, and normalizes
  AUDIT answers back to the canonical symbol. This is required by the MT4 EA,
  which rejects an ORDER whose symbol differs from its chart; the MT5 EA
  ignores the field.
- The symbol picker stays usable while an engine is live, but only edits the
  UI preferences used by the next START; it never changes the running engine.
  The account-profile dropdowns stay locked while live.
- **STRATEGY BASELINE** shows the effective per-symbol `min_gap_points`,
  `max_spread_points`, `lot`, `exit_mode`, `combined_target_points`,
  `leg_tp_points`, `leg_sl_points`, `tp_points`/`sl_points`, the P2/P3 knobs
  (`commission_points`, `signal_mode`, `min_hold_sec`, `random_close_*`,
  `pair_confirm_ms`, `pair_tp_money`/`pair_sl_money`, `exit_dev_points`,
  `window`, `pair_slots`, `entry_order_type`, `entry_limit_offset_points`) and
  the E1 exit knobs (`use_close_gap`, `close_gap_points`,
  `close_gap_start_delay_ms`, `tp_sl_anchor`), loaded from the selected config
  and its sibling `risk_guard.ini`. The fields are editable; `Reload from
  config` discards edits. With `Apply baseline at START` checked, **START
  TRADING** writes `%LOCALAPPDATA%\hft-platform\strategy_override.ini` and
  `risk_guard.ini` (outside the repo) and appends `--strategy-override=<path>`
  and `--risk-guard=<path>`. The engine validates the strategy allow-list
  (`hft::kOverrideFields`) and the lot against the effective
  `max_position_per_symbol` (global or `<SYM>.*` in `risk_guard.ini`), then
  prepends it to its in-memory config. Repo
  config files are never modified and the override contains no ports or
  passwords.
  - The editor is one column per symbol with a selector; a restart banner warns
    that edits apply at the next START, and the per-field source badge shows
    `cfg` / `risk` / `override`. (The per-symbol "overview matrix" was removed:
    it duplicated system state and risked being misread.)
  - The exit knobs are **per symbol** (`<SYM>.*` with global `cfg.*` fallback):
    `use_close_gap` (0/1), `close_gap_points`, `close_gap_start_delay_ms`, and
    `tp_sl_anchor` (`entry|signal`). `tp_sl_anchor=signal` requires
    `order_venue=ea` (the position journal) and is refused (exit 2) otherwise.
  - **Exit behavior (A1–A4).**
    - A1: a stop-loss is **never** held by `min_hold_sec` / randomized closure;
      `protect_sl_from_hold` (default on) lets an SL exit immediately inside the
      hold window while TP/gap closes still wait.
    - A2: a spread-for-close gate holds a TP/gap close while a leg's book is
      abnormally wide (momentum always; TwoLeg/MultiLeg when
      `use_exit_spread_gate` is on). An SL is never gated.
    - A3: `tp_sl_anchor=entry` measures the bracket from the fill; `signal`
      measures from the strategy reference (slippage does not shift the target).
      The signal price is journaled (`O|` 8th field) and restored on restart.
    - A4: `use_close_gap` exits when the open position's favourable move reaches
      `close_gap_points` (after `close_gap_start_delay_ms`); it follows the hold
      policy and never blocks an SL. On a multi-slot TwoLeg (`pair_slots>1`)
      `use_close_gap` is refused (no per-slot ticket map) with exit 2.
    - The lock models (TwoLegLock / TwoLegSimpleHedge, `lock_type=buy|sell`) are
      **not implemented**; only the always-hedged `full` TwoLegStandard exists.
- **START TRADING** requires saved selection(s), a cTrade password for OneLeg,
  two TwoLeg profiles with different login/server (a different display name
  alone is not enough), a config symbol present in the config, a valid venue
  symbol and an existing config. It inherits the UI process environment; the
  selected cTrade profile supplies the cFIX password. It runs `hft_mvp.exe`
  from the UI directory as a hidden child, stdout+stderr in
  `%LOCALAPPDATA%\hft-platform\engine_ui_last.log`, with `--symbol=<canonical>`
  and explicit `--wire-a` / `--wire-b` (an empty field is sent as the
  canonical symbol, so a config `symbol_map` cannot override what this panel
  shows).
- **STOP TRADING** (hold 0.8 s) sits to the right of START and is enabled only
  while this UI can write commands and an engine is live (v2 snapshot or a UI
  child). It pushes `UiCmdEngineShutdown`; the engine prints `STOP requested by
  UI`, audits it, sets `entries_paused`, and breaks immediately after the v2
  command drain, before the v3 pass, probe, reconciler or tick. It then leaves
  its main loop through the normal shutdown
  path (save venue stats, preset autosave, join feeds, flush tick/trace/
  compliance writers). **It never flattens**: positions stay open at the
  broker and exits stop with the engine, and the panel says so in red while net
  lots or open tickets are non-zero. If nothing exits within 8 s:
  - a UI-launched child offers **FORCE TERMINATE (UI child)** (hold 0.8 s,
    `TerminateProcess`), explicitly warning that preset and venue-stat saves
    are skipped;
  - an engine-first process is not touched by the UI; the panel asks the
    operator to stop it externally (Ctrl+C).
- Engine argv carries an absolute config path, the selected canonical symbol and
  profile **names**; it never carries a password. The engine decrypts DPAPI at
  startup.
  Profile arguments override the legacy `connections.json` store and the repo
  config.

### Orders / Audit

- Engine audit trail (ORDER_INTENT v3, fills, closes, MIRROR/PAIR/REVERT,
  HOLD/SKIP, REJECT, WATCHDOG, RECOVERY, system controls), **newest first**.
- Filters: engine, kind, substring text (case-insensitive); timestamp column
  fixed-width, text stretches, kind colored (reject/revert red, fill green,
  hold/skip amber, open/pair info).
- Risk-manager and guard rejections are real rows under kind `REJECT`, not
  only counters: `RISK <gate>: <reason>` covers session drawdown, execution /
  slippage guards, max drawdown, volatility, margin, notional, daily loss,
  pair slots / twin state / twin grid, stale feeds and the risk-manager.
  The same engine/gate row repeats at most once per 30 s while the gate keeps
  rejecting; the counter still increments on every blocked signal.
- Row tooltip shows the full UTC timestamp, engine, kind and 160-character text;
  hovering a row pauses the list so it cannot move out from under the pointer.
- **Hold updates** freezes the visible list (the engine keeps auditing into
  the ring; dropped events are reported when it resumes).
- **Copy latest 200** copies the filtered rows as `ts | engine | kind | text`
  lines.
- **Export CSV** writes `audit_export_<unix-sec>.csv` in the UI working
  directory (gitignored), RFC-4180 quoting; header
  `ts_utc,engine,kind,text`.
- **Clear view** clears the UI list only, never the engine ring.
- If the UI falls behind the 4096-slot ring, the dropped count is surfaced.

### Backtester (S22, isolated)

`RUN ISOLATED BACKTEST` launches `hft_backtest.exe` (must sit next to
`hft_ui.exe`) as a **separate hidden process**. It is never a second
`hft_mvp`: the runner does not open the UI bridge, does not touch the live
snapshot and cannot write the command ring.

- Inputs: engine config JSON and one or more TFW1 `.tfx`, S20 provider
  `.ticks`, or directories of them, separated by `;`. Both are validated
  before spawn; relative paths resolve from the UI working directory and are
  passed to the child as absolute paths. Trace inputs share the host receive
  clock, so the CLI merges them chronologically. These inputs (and the trace
  directory below) live **only here**; Options no longer duplicates them, and
  the persisted keys are unchanged.
- **TRACE INPUTS**: `SCAN TRACE DIR` lists `.ticks`/`.tfx` files under the
  configured trace directory (default `state/trace`); checked files are
  appended to the tick list for that run. The directory is persisted with the
  other UI preferences, never in engine config.
- **EXECUTION MODEL OVERRIDE** (what-if, all venues): open ms, close ms,
  max adverse slip and zero-slip percent. The UI passes
  `--open-ms --close-ms --max-slip --zero-slip-pct`; config slippage/fees/seed
  stay in force, and `max-slip` is clamped up to the venue base slip so the
  effective model stays valid. The report JSON records the effective values.
- Working directory `%LOCALAPPDATA%\hft-platform\backtest`; stdout+stderr go
  to `backtest_last.log` in the UI state directory (read-only captured view
  in the tab). Reports are produced under
  `%LOCALAPPDATA%\hft-platform\backtest\state\reports`.
- **RESULTS** reads `backtest_summary.json` and `backtest_trades.csv`:
  aggregate KPI strip (ticks/trades/pairs/wins/win rate, gross/fees/net, max
  DD, Sharpe, avg points, open/pending, seed, effective execution model) and
  tabs **Orders**, **Equity**, **Gap**. Orders is the per-leg table with a
  filter and CSV export; Equity is cumulative net by close time; Gap is the
  realized leg-points distribution. **LOAD RESULTS** re-reads the reports,
  and a clean exit 0 reloads automatically.
- **SET AS BASELINE** copies the current summary to
  `%LOCALAPPDATA%\hft-platform\backtest_baseline.json`; the Compare view shows
  current vs baseline for aggregates and the effective execution model, with
  `EXPORT COMPARE CSV`. **CLEAR BASELINE** removes that file. Nothing is
  written into the repo.
- Status shows PID, elapsed time, exit code and the last run log; **STOP**
  terminates only the spawned child. Closing the UI stops it too.
- Paths are persisted by **Options**, not in engine config.
- The CLI remains equivalent:
  `hft_backtest <config.json> <file_or_dir> ... [--open-ms N]
  [--close-ms N] [--max-slip N] [--zero-slip-pct N]` (reports then land under
  the CLI working directory's `state\reports`).

## Bridge protocol

### v2 (`include/hft/ui_bridge.hpp`) — frozen

Named mapping `hft_ui_bridge_v2` — one allocation, three zones:

1. **Snapshot** — seqlock-protected POD blob (`UiSnapshot`), published
   engine→UI ~100 ms. Per-symbol slots (32) mirror `MetricsSnap`; the
   processor block mirrors the first active engine's strategy state.
2. **Audit ring** — 4096-slot `UiAuditEvent` (ts, kind, engine, text), engine
   overwrites, UI keeps its own read cursor; on attach the reader replays the
   recent backlog. Dropped events are counted and surfaced.
3. **Command ring (UI→engine — the ONLY control path)** — 256-slot
   `UiCommand` (ts, kind, target engine), UI writes, engine drains one command
   per loop iteration. A UI restart rewinds the cursor; the engine re-syncs.
   Commands: `StrategyStart`, `StrategyStop`, `FlattenAll`,
   `PauseEntries`, `ResumeEntries`, `EngineShutdown`. Empty target = all
   engines.

`EngineShutdown` (kind 6, additive) is a graceful stop request issued by the
Strategy Trading **STOP TRADING** button. The engine audits it, blocks new
entries, and breaks before the next trading step, then leaves its main loop
through the same path as a Stop-flag exit and flushes its journals, venue
stats and preset autosave. It does **not** flatten, cancel orders or send
a broker order; engines older than the kind simply ignore it, and the UI falls
back to a force-terminate of its own child after 8 s.

The engine never blocks on any of these; a UI crash has zero trading impact.
The UI may start **before** the engine: bridge readers retry every 500 ms and
attach when the named mapping appears. This is what makes START TRADING work
without reopening the UI.

Targeted flatten semantics (engine side): `FlattenAll` with a known target
closes that engine; in `twoleg` mode it expands to every engine of the same
symbol (the hedge is one position). An unknown target is a no-op with an audit
line `FLATTEN ignored - unknown engine` — a stale command must never widen
into "flatten everything". Empty target still means all engines.

### v1 metadata (`include/hft/ui_meta.hpp`) — optional

The v2 snapshot layout is frozen. Diagnostics that v2 never had live in a
separate named mapping, published next to it by the current engine:

- build identity (`__DATE__ __TIME__`), mode, environment (`LIVE/DEMO/REPLAY/CUSTOM`),
  account/login, host, PID;
- ready/entries enabled/paused, clock offset and breach, stale limit, point size;
- per engine (max 8): name/symbol/strategy/kind, stopped, entries paused,
  open positions, net lots, realized cents, orders/fills/closes/signals,
  gap x100, risk spacing remaining;
- per engine FAST/SLOW (twoleg: LEG A/LEG B) feed meta: source, role,
  connected/subscribed, price digits, last tick ns, bid/ask Px,
  spread points, TPS x10.

Seqlock discipline is identical to v2 (odd seq = writer mid-update, reader
retries). A publisher that finds an odd seq from a crashed predecessor resets
it to 0 (otherwise every new generation would be rejected as torn). The UI
clamps `engine_count` to the array size and forces every char field to
terminate before rendering — shared memory is untrusted input.

If the mapping is absent, the UI is in **META OFF** mode: v2 still works, the
Datafeed/Protection panels are replaced by an explanation, never by zeros.

### v1 schedule (`include/hft/ui_schedule.hpp`) — optional

A third named mapping carries the S20 entry gate without touching frozen v2 or
meta v1 layouts: `enabled`, `state` (`DISABLED`/`OPEN`/`CLOSED`/
`NEWS BLACKOUT`/`INVALID`), absolute `next_change_ns`, start/end minutes,
weekday mask and up to 16 absolute news windows. Same seqlock discipline as
meta v1. Absence means **schedule diagnostics unavailable**, never "entries
open"; the engine still enforces its own gate.

### v1 trade journal (`include/hft/ui_trades.hpp`) — optional

An additive mapping, `hft_ui_trades_v1_<namespace>`, carries the
confirmed closes behind the workspace **Orders** table. One fixed-size row per
broker `FILLED` close holds the engine/symbol, entry side, exact
fixed-point entry/exit/requested prices and lots, adverse entry and exit
slippage in points, Execution and Execution2 (entry fill / close fill) in ms,
hold time, realized points and account currency, strategy gap and a short close
reason. The ring holds the newest 256 rows and a lifetime total.

The writer only appends after `PositionKeeper::on_report` accepted a FILLED
close; a rejected close is never journaled. The reader uses the same seqlock
retry as meta v1. Absence means the engine is older: Orders shows the
audit-derived lifecycle and explicitly says the structured journal is off. It
never fabricates P50/P95 or slippage.

### Namespacing (`HFT_UI_BRIDGE`)

Both engine and UI read `HFT_UI_BRIDGE` at startup. A non-empty value suffixes
all mappings `hft_ui_bridge_v2`, `hft_ui_meta_v1`, `hft_ui_schedule_v1`,
`hft_ui_schedule_v2`, `hft_ui_trades_v1` and the single-controller mutex:

```
HFT_UI_BRIDGE=replay1
hft_mvp.exe config\backtest_replay.json   -> hft_ui_bridge_v2_replay1
                                          -> hft_ui_meta_v1_replay1
                                          -> hft_ui_schedule_v1_replay1
                                          -> hft_ui_trades_v1_replay1
hft_ui.exe                                -> hft_ui_bridge_v2_replay1
                                          + hft_ui_schedule_v1_replay1
                                          + hft_ui_trades_v1_replay1
                                          + mutex hft_ui_control_v1_replay1
```

This keeps a replay/backtest engine from overwriting the live snapshot (and
from sharing the command ring) when both run on one PC. The value must match in
both processes; unset/empty is the production default. Only `[A-Za-z0-9_]`
and similar ASCII are expected (the name is appended verbatim).

## Thread / latency guarantees

1. The engine runs in its own process. The UI is a pure observer: it reads two
   shared-memory seqlocks (`UiSnapshot`, `UiMetaBlob`), the optional schedule
   and trade-journal seqlocks and an audit ring. No
   locks are shared; the engine never blocks on the UI and a UI crash has zero
   trading impact. Control is one-way through the bounded command ring.
2. The UI render loop is capped at ~60 fps (vsync + frame gate). It samples
   the bridge once per frame (30 Hz worst case — well below the tick rate).
3. No per-frame container growth in steady state: the audit trail uses a
   fixed 512-entry ring, the latency chart a fixed 600-sample ring, strings
   render from fixed buffers (small helpers stay in SSO). Audit CSV export is
   click-only.
4. Latency chart is min/max-decimated per pixel column before drawing.
5. CPU/MEM sampled at >=1 s cadence on the render thread (cheap OS counters);
   DISK is C: used space; UTC clock derives from the engine snapshot timestamp.
6. Status bar shows CPU/MEM/DISK, env/mode, engine, uptime, PID, bridge age,
   each feed's source + `ok`/`wait`/`down` link + last-tick age, remaining order
   spacing and UTC — the engine keeps trading if the UI lags or dies, and the
   UI tells you when the data it shows is old.

## Verification

- `hft_tests` (ALL TESTS PASSED) and `hft_tests_roadmap` (ALL ROADMAP TESTS
  PASSED). Windows ctest also runs `stop_acceptance` (7/7); Linux remains
  6/6 headless. Run from the **repo root** — model fixtures load from `models/`
  relative to CWD. The bridge is not on the hot path.
- Smoke: start `hft_ui.exe` alone, save an MT5 and a cTrade profile (MT4
  optional), open **Strategy Trading**, pick OneLeg/TwoLeg and the executor(s),
  leave the symbol and venue symbol as the config defaults (or type matching
  values), then press **START TRADING**. The child `hft_mvp.exe` appears with
  `--symbol`, profile names and no passwords in argv; the same UI flips to
  ENGINE LIVE, `bridge <n>ms` counts up, feeds show FRESH/STALE/NEVER,
  positions/audit populate, and START locks. With no position open, hold
  **STOP TRADING** 0.8 s: the log shows `STOP requested by UI` and `entries
  blocked`, the engine exits `0` without evaluating another entry, the UI
  returns to ENGINE OFFLINE, and venue stats/preset files were written.
  `ctest -R stop_acceptance` automates the same command-ring path against an
  idle UDP engine. A symbol outside the config or a malformed venue symbol
  keeps START disabled with a red reason.
- Screenshots: `tools/cap_ui.ps1` (window) and
  `tools/cap_ui_tab.ps1 -Tab <0..7> -Out <png>` (click nav tab, then capture).
- Isolated metadata check:
  ```
  set HFT_UI_BRIDGE=replay1
  hft_mvp.exe config\backtest_replay.json
  hft_ui.exe
  ```
  The default (live) UI/engine remain untouched; both windows show `REPLAY`.
- Workspace: select each engine in the rail; Overview must match that engine's
  meta counters, Datafeed Analyse must show the same source/bid/ask/spread/TPS
  as meta v1 (average/peak are UI-observed), Chart must collect samples within
  ~1 s and Hold must stop the sample count increasing, Save Trace must write a
  CSV under `%LOCALAPPDATA%\hft-platform\traces`, and Debug must show a gate
  matrix whose PASS/BLOCK follows the visible entries/guard/feed fields. No
  flatten button exists in Workspace.
- Orders/Trades: run one entry->close cycle offline (stub venue or replay);
  Orders must show one row with entry/exit, Execution/Execution2, hold and
  P&L; EXPORT CSV must match the row. An older engine without
  `hft_ui_trades_v1` must show the audit fallback and the journal-off sentence,
  never zeroed percentiles.
- Discovery/Feed: Discovery bucket counts must sum to the Orders count and its
  EXPORT must not invent a percentile when the journal is absent. Feed waits
  for both tick stamps, histogram bins must sum to the sample count, and
  EXPORT SKEW must match the visible p50/p95; READ `summary_feed.csv` must
  point at the engine trace directory or say `not found`. Neither tab sends a
  command.
- Backtester results: run with `--open-ms`/`--close-ms`/`--max-slip`/
  `--zero-slip-pct`; the summary JSON must show the same effective model for
  the fallback and every venue. LOAD RESULTS must fill the KPI strip and the
  Orders/Equity/Gap views from that run; SET AS BASELINE then a second run must
  show finite deltas in Compare and write only under LOCALAPPDATA. STOP must
  leave the live engine snapshot advancing and `tasklist` must show no
  second `hft_mvp`.
- Schedule: enable a short window in an isolated namespace; the engine prints
  `SCHEDULE ...`, the UI Schedule tab shows the same state, next boundary and
  news windows. `--check-config` reports the effective window. An old engine
  without the mapping shows `SCHEDULE MAPPING OFF`, never `OPEN`.
- Backtester: RUN in an isolated namespace; the tab shows a PID, then
  `completed (exit 0)` and the captured summary. Confirm the live engine's
  snapshot age keeps advancing and `tasklist` shows no second `hft_mvp`.
- UI-P2 offline: with no engine, run at 1280x900, 1480x900 and 1920x1000 and
  cycle 100/125/150%. The title/status group, all eight nav labels, Processors
  controls and the wrapped bridge sentence must fit without horizontal
  clipping; the glossary scrolls to `REPLAY`. F1 opens/closes Help, Ctrl+K
  opens the palette with an empty query, typing filters, Enter navigates
  (never trades) and Esc closes. MARK CHECKLIST SEEN, font/HC/compact,
  detached Chart/Orders and their positions must survive a clean restart.
  F5 and Ctrl+Shift+F must be no-ops while `META OFF`/`armed no`; the palette
  must still show no trading command.
- UI-P2 offline re-check (2026-12-03, 1480x900, `META OFF`): all eight nav
  labels, F1 Help (checklist shows `[WAIT]`/`[READY]`, Glossary and Hotkeys
  tabs) and Ctrl+K (navigation-only list plus the explicit "Trading controls
  are not in this palette" line) render correctly; Esc closes the palette and
  F1 closes Help. At 150% font the bar wraps to two rows and the port fields
  show all five digits; the previous fixed widths clipped "Strategy Trading"
  and "20005", so the bar now sizes columns from the label text and wraps,
  and port inputs size from `GetFontSize()`. Font/HC/compact survive a
  restart (`font_scale=150`, `high_contrast=1`, `compact_density=1` persisted)
  and the defaults restore cleanly.
- UI-P2 live trace views (checked 2026-12-01 on the XAUUSDs safe run): after
  `READ summary_feed.csv` the SESSION SUMMARY table shows its header and the
  FastFeed/QuoDemo row in full (the earlier `ScrollY`-without-height table
  clipped it and was removed). `READ summary_trades.csv` on a zero-trade
  session reports `loaded 0 data rows + header` and the Discovery table says
  the summary has no closed-trade rows; it never fabricates zeros.
- UI-P2 20-trade Orders/log parity (checked 2026-12-02, entry-enabled demo
  run on XAUUSDs, `min_gap_points 50`, `close_after_sec 20`): the engine
  session ended flat after 50 orders / 25 confirmed closes / 0 rejects /
  0 unmatched. Workspace Orders published 25 rows over `hft_ui_trades_v1`
  and `EXPORT CSV` wrote all 25; the engine compliance journal has 25 close
  FILLED rows, and 24 of the 25 UI rows match a journal close 1:1 by
  timestamp with exit price equality. The three deviations are all from two
  STACKED-position cycles, not a feed bug: when a new signal fired while a
  position was open, the entry fill reduced the book (its fill is counted in
  the journal as an odd/close id but has no `close_orders` ref, so no UI
  row), and the double close of the stacked tickets then pairs off-by-one.
  The remaining UI row and journal close match in count and timestamps but
  differ in exit price by one tick for the same reason. Win counts also
  differ by one by construction: `summary_trades.csv` scores each closed
  ticket against its own entry fill (9 wins), while UI rows score against
  `keeper.avg_entry()` at close-send time, which a stacked cycle had already
  reset (8 wins with two `entry_px 0` rows). Parity therefore holds at the
  count level (25 = 25 = engine `closes`), the timestamp level (24/25
  strict 1:1, the last one explained), and every non-stacked price.
- UI-P2 frame budget: the Debug view reports `ui cpu work last / avg / max`
  (throttle to just before Present) and `ui frame interval / fps`
  (Present-to-Present). Measured 2026-12-01 in an isolated `tenproc` replay
  namespace with 8 rail processors and 10 strategy tabs: cpu work 1.41 ms avg
  (1.21-1.52 ms samples, 25 ms max) and a 10.97 ms frame interval (91 fps);
  frame pacing is vsync-only because an added software wait moved the render
  off the vblank boundary and produced 33 ms frames. These are UI-side numbers
  kept out of the bridge; they are not a hard real-time guarantee and depend on
  the host, refresh rate and whether the window is focused/minimized.
- Contrast: by sRGB relative-luminance calculation, the text tokens
  (`foreground`, `mutedFg`, `positive`, `negative`, `info`, `warnFg`, `idle`,
  `warn`, `destructive`, high-contrast disabled) are at least 4.5:1 on
  background/primary/secondary/card/muted; the tightest pair is
  destructive/secondary at 4.70:1. Hold-button text on danger-solid is 4.62:1.
  `border` is a non-text separator and is not claimed as a 3:1 UI boundary.
- Single controller: start a second `hft_ui.exe` with the same namespace; it
  must show `OBSERVER`, disable its controls and not advance its command ring.
- UI-induced engine latency: compare latency metrics with UI open vs closed;
  the bridge is a read-only seqlock + ring write per ~100 ms, no contended lock.

## Known limits (UI-P0 + UI-P1/P2)

- The UI retries a missing bridge mapping every 500 ms until it attaches.
  It does not detect an engine restart by name; the restarted engine reuses the
  section while a UI handle keeps it alive.
- START TRADING is the only launcher in the UI. Opening `hft_mvp.exe` directly
  still starts a headless engine. Closing the UI does not stop a running
  engine; **STOP TRADING** on the Strategy Trading tab blocks new entries,
  requests a graceful shutdown and never flattens. A UI child that misses the
  8 s window can be force-terminated from that tab (that path skips
  preset/venue-stat saves).
- Metadata is one blob per namespace: an engine and its UI share it, but two
  engines with the same namespace are not supported (they would fight over
  the mapping) — use `HFT_UI_BRIDGE` for the second engine.
- Engine meta lists at most 8 engines; the v2 snapshot still covers 32 symbol
  slots.
- A META OFF / v2-only engine has no feed/guard diagnostics and no per-engine
  flatten. Pre-S20 engines also show `SCHEDULE MAPPING OFF`; the UI never
  infers that entries are open.
- Positions, orders and P&L shown are the engine's book; the broker book is
  ground truth via the EA `AUDIT`/`POS` lines in the engine log.
- Workspace history is in-memory only (10 Hz, 2048 samples per engine, about
  205 s) and is lost on UI restart. **SAVE TRACE** writes that UI ring to
  `%LOCALAPPDATA%\hft-platform\traces`; it is not the engine S20 `.ticks` trace.
- The Orders table reads the engine's additive `hft_ui_trades_v1` ring (newest
  256 confirmed closes). Before this mapping exists it falls back to the
  512-entry UI audit ring and says so; neither is a broker ticket archive, and
  P&L fields are display copies of the engine's exact integers. Discovery uses
  that same 256-row window; it is not the full session history.
- Feed Speed Compare is a UI sampling view. It records a skew sample when the
  newest fast or slow tick stamp changes (about 10 Hz observation), labels the
  direction from the shared receive clock, and never fabricates a matched
  update pair. It is not the engine S20 `summary_feed.csv` counter; the READ
  button shows that file separately and only when pointed at the trace dir.
- Trades Discovery's SESSION SUMMARY is a read-only parse of the first 64 rows
  of `summary_trades.csv` and assumes the documented 13-column schema. A
  missing/reformatted file is reported, never replaced with zeros.
- The Backtester RESULT views parse `backtest_summary.json` by key and
  `backtest_trades.csv` by the documented 15-column schema. The equity curve
  and Gap buckets are derived from the closed legs in the report; open legs at
  the end stay marked by the runner and are not marked to market here. The
  compare baseline is a copy under LOCALAPPDATA and is not a broker report.
- Schedule: named profiles and holiday dates are config-file; the workspace can
  edit the live window/timezone/holidays and per-tab link for the running engine
  only (process memory, not persisted). UTC remains the default; New York and
  London DST are automatic. News windows are absolute timestamps, not recurring
  events.
- Strategy Baseline edits the config symbol read from the selected config (the
  first `symbols` entry when unset) and is session-scoped (reloaded from the
  config at the next UI start). The config symbol selects the pair's economy;
  the per-leg symbol field is the broker's wire spelling. The baseline cannot
  change symbols, venues, ports, risk limits or passwords; the engine keeps
  those in the repo config/profile store.
- TwoLeg rejects legs whose profiles resolve to the same broker account
  (login + case-insensitive server), even when the display names differ. A
  profile without login/server cannot prove identity, so the different-name
  check still applies to that pair.
- For a UI-launched engine the per-leg symbol is passed explicitly as
  `--wire-a` / `--wire-b`; provider/global `symbol_map` is not consulted. An
  engine-first `hft_mvp` launch keeps the old fallback (provider map, then
  global map, then canonical).
- The Backtester runner simulates the config's strategies and writes reports
  under its own state directory; it is not a tick-by-tick reconstruction of
  the live session and does not replay encrypted TFWE journals. It supports
  one-leg momentum/meanrev and `twoleg`/`oneleghidden`/`multileg` pairs, but
  not S12 broker specs, fill modes/partial rejects, S7 reconciliation or the
  S20 entry gate.
- Catalogue (S1) is an offline discovery/inventory surface: it does not log in
  to MT5 or send a FIX session, and a Trades Discovery hint is only the explicit
  flag found in the export. The final Trades Discovery check stays in the live
  terminal/broker session after market open. Probe latency is session-only and
  is not persisted.
- Detached Chart/Orders are ImGui top-level windows inside the single `hft_ui`
  Win32 window; OS multi-viewport and true multi-monitor windows are not
  enabled. Move/resize the whole UI window across monitors; panel positions
  persist in `hft_ui_layout.ini`. Window reset takes effect at the next launch.
- UI-P2 does not implement SMTP or Telegram delivery; those belong to S23
  Alerts, which remains out of scope. Sound is a local `MessageBeep` only.
- F5 and Ctrl+Shift+F are no-ops without fresh meta v1; Ctrl+Shift+F arms a
  consequence but never bypasses the visible press-and-hold confirmation.
  The command palette intentionally has no trading command and never becomes
  a second control path.
- The per-sub-tab connector registry is an offline descriptor surface: it opens
  no socket, reads no credential and persists nothing. `native` rows point at
  adapters already in this repository (IC Markets cFIX, cTrader, generic
  FIX/hftfeed, MT5 EA, MT4 EA, UDP/DPDK, replay); every other row is `template`
  (validated routing text only), `catalogued` (no settings body or wire codec)
  or `deferred` (remote relay). The MT4 MQL4 source is shipped and has demo
  acceptance for attach, quote, fill, PROTECT, STOP with open tickets and
  partial close, pending expiry and reported PROTECT outcomes. Venue-specific
  FIX adapters
  (LMAX/PrimeXM/oneZero/Integral/FlexTrade/Fortex/Dukascopy/Saxo/CFH/Exante/
  Celer/CBOE/Euronext/dxFeed), crypto adapters (Binance/Bitfinex) and
  FastMatch ITCH, M4/M5 server bridges remain template/catalogued only.
  Live logon, quote subscription, order routing and Trades Discovery remain
  deferred until market open with real accounts.
- S17 Copier, S18 Remote, S19 Clicker and S23 Alerts are intentionally out of
  scope for this UI. There is no remote control surface beyond the local
  shared-memory command ring.
- `imgui.ini` (next to the exe) persists window/tab and CollapsingHeader state;
  delete it to reset the layout. `DefaultOpen` loses to a stored ini state.
- Secrets: named MT5/cTrade profiles are DPAPI-encrypted outside the repo.
  MT5 login/password/server are terminal reference fields, not engine login.
  The cTrade password is decrypted by the engine only. Engine argv contains
  profile names and an absolute config path, never a password. A terminal
  login still happens only in MT5.
