# hft_ui — Desktop UI

Dear ImGui (docking branch) + Win32/DX11, C++20. CMake target `hft_ui`
(`apps/ui/main_ui.cpp`), links `hft_core` (UiBridge reader) + `imgui`
(vendored under `third_party/imgui`). Windows-only; Linux runs headless
without a bridge.

## Layout map

```
+--------------------------------------------------------------+
| Title bar: build, login, ENGINE LIVE/STALE pill, UTC clock   |
+--------------------------------------------------------------+
| Nav: [Dashboard] [Processors] [Orders / Audit]                |
+----------------------------------------------+---------------+
| Content (per tab)                            |               |
|  Dashboard: metric strip, positions table,   |               |
|  latency chart (pause/resume/wheel-zoom/     |               |
|  reset, dashed combined-target line, text    |               |
|  readout always visible)                     |               |
|  Processors: OneLeg/TwoLegHedge/MLAlpha rows |               |
|  Orders/Audit: ORDER_INTENT v3 trail         |               |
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

Fonts: Consolas (monospace numerics — swap for JetBrains Mono by dropping the
ttf next to the exe), Segoe UI (labels). Prices/lots render from engine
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

## Bridge protocol (`include/hft/ui_bridge.hpp`)

- Named mapping `hft_ui_bridge_v1`: header (magic/version/seqlock/audit
  cursor) + `UiSnapshot` blob + 4096-slot `UiAuditEvent` ring.
- Writer (engine, `UiPublisher`): seqlock publish (seq odd = mid-write), audit
  ring overwrite (reader lags = dropped, counted).
- Reader (UI, `UiReader`): torn-read retry, audit drain with own cursor,
  miss count surfaced in the Audit tab.

## Screens

- **Dashboard** — metric strip (ticks/orders/fills/latency/ready), positions
  table (per-symbol slots), tick-to-trade latency chart.
- **Processors** — TwoLegHedge / OneLeg / MLAlpha rows from the snapshot
  (state, armed, open tickets, combined target). Controls (start/stop) attach
  to the engine command channel in a later phase.
- **Orders / Audit** — full engine audit trail (intent -> legs -> fills ->
  orphan reverts), newest first, clipper-scrolled.

## Verification

- `hft_tests` stays green (38 checks) — the bridge is not on the hot path.
- Smoke: run `hft_mvp.exe config/oneleg_live.json` + `hft_ui.exe`; the title
  pill flips to ENGINE LIVE, positions/audit populate, UI stays responsive
  with an open hedge pair.
- UI-induced engine latency: the bridge is a read-only seqlock + ring write
  per ~100 ms — no lock the engine can contend on; compare latency metrics
  with UI open vs closed to confirm parity.
