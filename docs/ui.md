# hft_ui — Desktop UI

Dear ImGui (docking branch) + Win32/DX11, C++20. CMake target `hft_ui`
(`apps/ui/main_ui.cpp`), links `hft_core` (UiBridge reader + connections store)
+ `imgui` (vendored under `third_party/imgui`). Windows-only; Linux runs
headless without a bridge.

## Layout map

```
+--------------------------------------------------------------+
| Title bar: build, login, ENGINE LIVE/STALE pill, UTC clock   |
+--------------------------------------------------------------+
| Nav: [Dashboard] [Processors] [Connections]                  |
|      [Orders / Audit] [Backtester]                           |
+----------------------------------------------+---------------+
| Content (per tab)                            |               |
|  Dashboard: metric strip, positions table,   |               |
|  latency chart (pause/resume/wheel-zoom/     |               |
|  reset, dashed combined-target line, text    |               |
|  readout always visible)                     |               |
|  Processors: TwoLegHedge / OneLeg / MLAlpha   |               |
|    cards + Start/Stop, Pause/Resume, Flatten |               |
|  Connections: MT5 / cTrader FIX / hftfeed    |               |
|    editors + Save (DPAPI store)              |               |
|  Orders/Audit: ORDER_INTENT v3 trail         |               |
|  Backtester: launch replay run + results     |               |
+--------------------------------------------------------------+
| Status bar: CPU %, MEM %, engine uptime, UTC                  |
+--------------------------------------------------------------+
```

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
| focus ring | #FFFFFF 2px |

Fonts: **JetBrains Mono bundled** at `assets/fonts/JetBrainsMono-Regular.ttf`
(relative to the exe — start `hft_ui.exe` from `build_release\Release`), Consolas
fallback when missing; Segoe UI for labels. Prices/lots render from engine
integers (fixed-point fidelity; never float-formatted money).

## Thread / latency guarantees

1. The engine runs in its own process. The UI is a pure observer: it reads a
   shared-memory seqlock snapshot (`UiSnapshot`, refreshed ~100 ms by the
   engine) and an audit-event ring (`UiAuditEvent`). No locks are shared; the
   engine never blocks on the UI and a UI crash has zero trading impact.
2. The UI render loop is capped at ~60 fps (vsync + frame gate). It samples
   the bridge once per frame (30 Hz worst case — well below the tick rate).
3. No heap allocations in the steady-state frame: the audit trail uses a
   fixed 512-entry ring, the latency chart a fixed 600-sample ring, strings
   render from fixed buffers.
4. Latency chart is min/max-decimated per pixel column before drawing.
5. CPU/MEM status sampled at >=1 s cadence on the render thread (cheap OS
   counters); UTC clock derives from the engine snapshot timestamp.
6. Status bar shows the engine uptime/liveness watchdog — the engine keeps
   trading if the UI lags or dies.

## Bridge protocol (`include/hft/ui_bridge.hpp`, v2)

Named mapping `hft_ui_bridge_v2` — one allocation, three zones:

1. **Snapshot** — seqlock-protected POD blob (`UiSnapshot`), published
   engine→UI ~100 ms. Seqlock: odd `snap_seq` = writer mid-update; the UI
   retries torn reads. Per-symbol slots (32) mirror `MetricsSnap`; the
   processor block mirrors the first active engine's strategy state
   (`UiProcKind::OneLeg / TwoLegHedge / MLAlpha`). The publisher prefers an
   engine with open positions or an armed pair, else the first engine —
   **the processor card shows the live gap even while flat**.
2. **Audit ring** — 4096-slot `UiAuditEvent` (ts, kind, engine, text),
   engine overwrites, UI keeps its own read cursor; a lagging UI drops
   events and surfaces the miss count in the Audit tab. On attach the
   reader replays the latest backlog (up to one table screen) so a UI
   opened after the engine still shows recent activity.
3. **Command ring (UI→engine — the ONLY control path)** — 256-slot
   `UiCommand` (ts, kind, target engine), UI writes, engine drains one
   command per loop iteration. A UI restart resets the write cursor; the
   engine detects the rewind and re-syncs. The engine never blocks on the
   ring.

Commands (`UiCommandKind`): `StrategyStart`, `StrategyStop`, `FlattenAll`,
`PauseEntries`, `ResumeEntries`. An empty target engine means "all".

## Screens

- **Dashboard** — metric strip (ticks/orders/fills/latency/ready), positions
  table (per-symbol slots), tick-to-trade latency chart with pause/resume,
  wheel zoom, reset and a dashed combined-target line.
- **Processors** — one live card per strategy type read from the snapshot:
  - TwoLegHedge: A/B bid-ask quotes, locked entry gap, combined pts/target,
    armed latch, open stack n/max, wall-clock status (RUNNING / IDLE /
    STOPPED (UI)).
  - OneLeg (fast-leads momentum): fast/slow price, current gap pts, min gap.
  - MLAlpha: weights w0..w3 + bias, last score / threshold, online updates.
  Card titles follow the live snapshot engine symbol (`OneLeg momentum (XAUUSDs)`,
  controls read `STOP XAUUSDs/A`) — no symbol is hardcoded in the UI.
  Controls: **START / STOP** per processor (STOP gates entries — exits keep
  working), **Pause / Resume entries**, **FLATTEN ALL** (red, 2 px border,
  always top-right, double-confirm: first click arms, second click sends).
  Wired to the command ring; the engine acknowledges every command in the
  audit trail ("STOP (UI)", "FLATTEN ALL (UI)", ...).
- **Connections** — editor for the three connection profiles. Persisted
  OUTSIDE the repo at `%LOCALAPPDATA%\hft-platform\connections.json`; password
  fields DPAPI-encrypted (`DPAPI|` prefix, CryptProtectData — machine+user
  bound). The repo policy "secrets never in config files" is preserved.
  - MT5 Connection (TradeQuo): `name`, `login`, `password`, `server` — these
    are the **terminal login** (reference only; the bridge EA needs just the
    ports); `feeder_port` (default 20003) / `executor_port` (default 21003).
  - cTrader FIX API (ICMarkets): `host` (demo.cfixapi.com), `port_plain`
    5201, `port_ssl` 5211, FIX API `password`, `sender_comp_id`,
    `target_comp_id` (cServer), `sender_sub_id` (QUOTE/TRADE).
  - hftfeed (FIX 4.4): e-mail `login` (553=), `password`, `host`
    (fix-server.hftfeed.com), `port` 9030 plain / 9031 SSL; SenderCompID,
    TargetCompID (FixServer), SenderSubID + TargetSubID (QUOTE).
  The engine consumes the file at startup after `load_app_config` (overrides
  cfix host/port/password, MT5 ports, hftfeed) — passwords enter the process
  at runtime only.
- **Orders / Audit** — full engine audit trail (intent -> legs -> fills ->
  orphan reverts, MIRROR / PAIR / REVERT / HOLD / SKIP), newest first,
  clipper-scrolled; surfaces dropped-event counts when the UI lags.
- **Backtester** — "RUN BACKTEST" spawns `hft_mvp.exe config\backtest_replay.json`
  (replay fixtures, stub fills) from `build_release\Release` via
  CreateProcessW; the tab shows the resulting session counters
  (ticks/orders/fills/rejects/realized) from the live snapshot.

## Verification

- `hft_tests` stays green (38 checks; run from the **repo root** — model
  fixtures load from `models/` relative to CWD). The bridge is not on the
  hot path.
- Smoke: start the engine first (`hft_mvp.exe ../../config/twoleg_live.json`),
  then `hft_ui.exe` from `build_release\Release` (font assets are relative to
  CWD). The title pill flips to ENGINE LIVE; positions/audit populate; the
  Processors card shows live leg quotes even when flat. The UI must start
  after the engine — it only attaches to an existing mapping.
- Screenshots: `tools/cap_ui.ps1` (capture window) and
  `tools/cap_ui_tab.ps1 <tab> <out.png>` (click nav tab, then capture).
- UI-induced engine latency: the bridge is a read-only seqlock + ring write
  per ~100 ms — no lock the engine can contend on; compare latency metrics
  with UI open vs closed to confirm parity.

## Notes

- `imgui.ini` (next to the exe) persists window/tab and CollapsingHeader
  state — `DefaultOpen` loses to a stored ini state. Delete `imgui.ini` to
  reset the layout to defaults.
- Secrets: the UI does not touch secrets beyond the DPAPI store; MT5
  passwords stay in the terminal login dialog, engine credentials come from
  env vars (`CFIXAPI_PASSWORD`, `HFTFEED_PASSWORD`, ...) only.
