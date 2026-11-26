# hft_ui — Desktop UI (UI-P0 + UI-P1 workspace)

Dear ImGui (docking branch) + Win32/DX11, C++20. CMake target `hft_ui`
(`apps/ui/main_ui.cpp`), links `hft_core` (UiBridge reader + connections store
+ UiMeta reader) and `imgui` (vendored under `third_party/imgui`).
Windows-only; Linux runs headless without a bridge.

The UI is an operator workstation for a trading engine that keeps running
without it. UI-P0 is the safety/correctness batch: no fake identity, no fake
zeroes, no one-click flatten, deterministic control of which window can
command the engine, and enough feed/guard diagnostics to understand a
standstill without reading logs. UI-P1 adds a per-processor workspace
(Overview / Chart / Orders / Log / Debug / Settings) while every command path
stays in Processors: one controller, arm-to-confirm, no duplicate flatten.

## Layout map

```
+-----------------------------------------------------------------------------+
| [DEMO] hft-platform  cfix demo.cfixapi.com acct 10139618  ( ) ENGINE LIVE   |
|                                                  bridge 41ms  20:41:02 UTC |
+-----------------------------------------------------------------------------+
| Dashboard | Processors | Connections | Audit | Backtester | Workspace |
+-----------------------------------------------------------------------------+
| ALL SYSTEMS NOMINAL                                                         |
+-----------------------------------------------------------------------------+
| Content (per tab)                                                           |
|  Dashboard: metric strip, DATAFEED ANALYSE, positions, latency chart        |
|  Processors: engine table + selection, DATAFEED ANALYSE, PROTECTION,        |
|              Pause/Resume entries, START/STOP, FLATTEN engine, FLATTEN ALL  |
|  Connections: MT5 / cFIX / hftfeed editors, dirty state, restart banner      |
|  Orders / Audit: newest-first trail, engine/kind/text filters, hold, copy,  |
|                  CSV export, clear view                                     |
|  Backtester: live-session counters (clearly labelled) + CLI instructions      |
|  Workspace: processor rail + Overview/Chart/Orders/Log/Debug/Settings        |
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
  - Arming: the first click arms for 5 s, the label becomes
    `CONFIRM ...` with a countdown, **Esc** cancels, leaving the tab cancels,
    and a click within 0.5 s of arming is ignored (double-click protection).
  - On a v2-only engine (no metadata) the per-engine flatten is disabled
    (FLATTEN ALL remains the only actionable control), because v2 cannot
    identify which engine a targeted command would hit.
- **Observer mode**: only one hft_ui per namespace may send commands. A second
  instance opens read-only, shows an `OBSERVER` tag in the title bar and the
  alert strip, disables every control and Connections editing. Close the
  controlling UI, then restart the observer to take control (an already-open
  observer never auto-promotes).

### Workspace (UI-P1 batch 1)

Read-only diagnostic workspace for one selected processor. It **never sends an
order**; START/STOP, pause/resume and armed flatten remain in Processors so
there is still exactly one control path.

- **Rail** — one row per engine: state dot plus text
  (`RUNNING` / `PAUSED` / `GUARDED` / `STOPPED` / `STALE`), symbol/strategy,
  net lots, realized P&L, open positions and signals. Click it to select;
  selection is shared with Processors.
- **Overview** — KPI strip (net, realized, open, signals, orders, fills,
  closes, gap), a FAST vs SLOW comparator (source, connected, subscribed,
  bid, ask, spread, last-tick age, TPS, feed state, slow-minus-fast mid in
  points), guard state, and the latest seven audit lines for that engine.
- **Chart** — fixed-point price panel (fast and slow bid) and gap panel
  (fast minus slow, points), 30/60/120 s window. Sampling is 10 Hz into a
  fixed 2048-sample ring per engine, in memory only; **Hold** freezes
  sampling, **Reset** clears it. Nothing here changes engine behaviour.
- **Orders** — audit-derived order lifecycle for the selected engine (newest
  250 in the UI ring). Broker ticket ids are text, not columns; this is not a
  replacement for the terminal history.
- **Log** — engine and global system events, newest 300, with an
  **All engines** switch and the shared text filter.
- **Debug** — raw bridge values: namespace/role, snapshot/meta age, build,
  PID, mode/env/account, point, engine counters and guards, both feed records,
  symbol book. No passwords or secrets.
- **Settings** — chart window/hold/reset, processor identity and a link back
  to Processors. Chart preferences are session-only.

If meta v1 is absent, the rail and workspace show an explanation and leave the
commands in Processors. An observer UI is read-only here as everywhere.

### Connections

- Labels sit above fields, inputs are max-width (420 px), passwords are masked.
- Three profiles: MT5 bridge (ports only; terminal login is reference), cFIX
  (host/quote port/FIX password/CompIDs), hftfeed FIX 4.4 (trial postponed).
- Each password field shows `stored (DPAPI, masked)` or
  `empty - not stored on this PC`, with a Clear button.
- Inert fields are explicitly marked: SenderSubID is assigned by the engine
  (QUOTE quote session, TRADE orders), the SSL port is stored but FIX sessions
  are plain TCP until TLS wiring lands.
- Editing sets `UNSAVED CHANGES`; **Save connections** is enabled only then,
  confirms with a flash confirmation, and raises **RESTART REQUIRED** (the engine
  reads the profile at startup only). **Reload from disk** discards the draft.
- Persisted at `%LOCALAPPDATA%\hft-platform\connections.json`; passwords are
  DPAPI-encrypted (`DPAPI|` prefix, machine+user bound). Secrets never enter
  the repo or engine config.

### Orders / Audit

- Engine audit trail (ORDER_INTENT v3, fills, closes, MIRROR/PAIR/REVERT,
  HOLD/SKIP, REJECT, WATCHDOG, RECOVERY, system controls), **newest first**.
- Filters: engine, kind, substring text (case-insensitive); timestamp column
  fixed-width, text stretches, kind colored (reject/revert red, fill green,
  hold/skip amber, open/pair info).
- **Hold updates** freezes the visible list (the engine keeps auditing into
  the ring; dropped events are reported when it resumes).
- **Copy latest 200** copies the filtered rows as `ts | engine | kind | text`
  lines.
- **Export CSV** writes `audit_export_<unix-sec>.csv` in the UI working
  directory (gitignored), RFC-4180 quoting; header
  `ts_utc,engine,kind,text`.
- **Clear view** clears the UI list only, never the engine ring.
- If the UI falls behind the 4096-slot ring, the dropped count is surfaced.

### Backtester

UI-P0 removed the in-window RUN button. It used to spawn a second `hft_mvp`
on the same bridge without capturing the process, so a run could silently
overwrite the live snapshot. The tab now:

- states that the counters shown are the **LIVE engine snapshot**, not a
  backtest result;
- keeps RUN disabled and documents the UI-P1 target (isolated bridge +
  recorded `.ticks` + measured latency/slippage model);
- points to the CLI: `hft_backtest <config.json> <file.tfx> [file2.tfx ...]`.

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
   `PauseEntries`, `ResumeEntries`. Empty target = all engines.

The engine never blocks on any of these; a UI crash has zero trading impact.
The UI must start **after** the engine (it attaches to an existing mapping).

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

### Namespacing (`HFT_UI_BRIDGE`)

Both engine and UI read `HFT_UI_BRIDGE` at startup. A non-empty value suffixes
both mappings and the single-controller mutex:

```
HFT_UI_BRIDGE=replay1
hft_mvp.exe config\backtest_replay.json   -> hft_ui_bridge_v2_replay1
                                          -> hft_ui_meta_v1_replay1
hft_ui.exe                                -> hft_ui_bridge_v2_replay1
                                          + mutex hft_ui_control_v1_replay1
```

This keeps a replay/backtest engine from overwriting the live snapshot (and
from sharing the command ring) when both run on one PC. The value must match in
both processes; unset/empty is the production default. Only `[A-Za-z0-9_]`
and similar ASCII are expected (the name is appended verbatim).

## Thread / latency guarantees

1. The engine runs in its own process. The UI is a pure observer: it reads two
   shared-memory seqlocks (`UiSnapshot`, `UiMetaBlob`) and an audit ring. No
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
6. Status bar shows bridge age and per-feed last-tick age — the engine keeps
   trading if the UI lags or dies, and the UI tells you when the data it shows
   is old.

## Verification

- `hft_tests` (ALL TESTS PASSED) and `hft_tests_roadmap` (ALL ROADMAP TESTS
  PASSED). Run from the **repo root** — model fixtures load from `models/`
  relative to CWD. The bridge is not on the hot path.
- Smoke: start the engine first, then `hft_ui.exe`. The pill flips to
  ENGINE LIVE, `bridge <n>ms` counts up, feeds show FRESH/STALE/NEVER,
  positions/audit populate. The UI must start after the engine; it only
  attaches to an existing mapping.
- Screenshots: `tools/cap_ui.ps1` (window) and
  `tools/cap_ui_tab.ps1 -Tab <0..5> -Out <png>` (click nav tab, then capture).
- Isolated metadata check:
  ```
  set HFT_UI_BRIDGE=replay1
  hft_mvp.exe config\backtest_replay.json
  hft_ui.exe
  ```
  The default (live) UI/engine remain untouched; both windows show `REPLAY`.
- Workspace: select each engine in the rail; Overview must match that engine's
  meta counters, Chart must collect samples within ~1 s and Hold must stop the
  sample count increasing. No flatten button exists in Workspace.
- Single controller: start a second `hft_ui.exe` with the same namespace; it
  must show `OBSERVER`, disable its controls and not advance its command ring.
- UI-induced engine latency: compare latency metrics with UI open vs closed;
  the bridge is a read-only seqlock + ring write per ~100 ms, no contended lock.

## Known limits (UI-P0 + UI-P1 batch 1)

- The UI attaches to the bridge once at startup. If it is opened before the
  engine, it stays stale until restarted (by design, documented above).
- Metadata is one blob per namespace: an engine and its UI share it, but two
  engines with the same namespace are not supported (they would fight over
  the mapping) — use `HFT_UI_BRIDGE` for the second engine.
- Engine meta lists at most 8 engines; the v2 snapshot still covers 32 symbol
  slots.
- A META OFF / v2-only engine has no feed/guard diagnostics and no per-engine flatten.
- Positions, orders and P&L shown are the engine's book; the broker book is
  ground truth via the EA `AUDIT`/`POS` lines in the engine log.
- Workspace history is in-memory only (10 Hz, 2048 samples per engine, about
  205 s) and is lost on UI restart. Orders/Log derive from the 512-entry UI
  audit ring, not from a broker ticket archive. Persisted presets, scheduler,
  alert rules and the isolated backtester remain UI-P1/P2.
- `imgui.ini` (next to the exe) persists window/tab and CollapsingHeader state;
  delete it to reset the layout. `DefaultOpen` loses to a stored ini state.
- Secrets: the UI does not touch secrets beyond the DPAPI store; MT5 passwords
  stay in the terminal login dialog, engine credentials come from env vars
  (`CFIXAPI_PASSWORD`, `HFTFEED_PASSWORD`, ...) only.
