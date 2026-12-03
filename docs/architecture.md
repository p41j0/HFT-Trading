# Architecture — hft-platform

Status: live-verified MVP+ (see README roadmap table). This document covers
the process model, data flow, protocols and the recovery/security design.

## 1. Processes

```
┌────────────────────────────┐        ┌──────────────────────────────┐
│ hft_mvp.exe (engine)       │        │ hft_ui.exe (observer/control)│
│ single-thread hot loop     │◄──────►│ render loop ~60 fps          │
│ + feed thread + metrics    │ shm v2 │ read-only snapshot + audit   │
└──────────┬─────────────────┘        └──────────────────────────────┘
           │ TCP (loopback)
   ┌───────┴────────┬───────────────────┬──────────────────┐
   │ MT5/MT4 EA     │ cFIX FIX 4.4      │ hftfeed (trial)  │
   │ :21003 / :21004│ quotes/trade      │ fast feed        │
   │ MqlPriceFeeder │ (TLS/plain)       │ postponed        │
   │ MqlTradeExecutor│                  │                  │
   └────────────────┘                   └──────────────────┘
```

- The engine is a single process; one feed thread polls sources into an SPSC
  `TickBuffer`, the main loop drains ticks and runs strategy/risk/execution.
- `hft_ui` attaches to the named shared memory created by the engine
  (`hft_ui_bridge_v2`). It may start before the engine: readers retry every
  500 ms and attach when the mapping appears. It never blocks the engine and a
  UI crash has zero trading impact.
- MT5/MT4 terminals host the EAs (`connectors/mt5/`, `connectors/mt4/`);
  the engine listens on loopback ports only.
- Metrics HTTP server runs in its own thread (loopback bind).

## 2. Data flow

```
feed(s) → TickBuffer → scheduler.route_all(tick)
        → per-symbol SymbolEngine:
            strategy.on_tick → poll_signal
            risk.validate → IOrderVenue.send_order → venue
        → Poll reports → PositionKeeper (source of truth)
        → journal (O/C), metrics, UI snapshot/audit, EA AUDIT reconcile
```

Per-symbol engines (`SymbolEngine`) carry: strategy instance, `PositionKeeper`,
`RiskManager`, per-ticket `open_pos`, `closing_tickets`, exit parameters and
the trade venue. A/B variants share one symbol via `route_all`; the scheduler
uses priority tiers with round-robin fairness.

## 3. Strategies

- **Momentum (OneLeg)**: fast venue leads slow venue by `min_gap_points`;
  execution on the slow venue (broker that pays). TP/SL or at-mean exits.
- **MeanReversion**: rolling mid mean, deviation-based entries, optional
  `exit_mode: at_mean`.
- **TwoLegSpread (hedge)**: cross-broker gap; primary on cheap venue plus an
  opposite mirror leg on the twin venue, fired in PARALLEL (ORDER_INTENT v3).
  - Orphan protection: one filled + sibling rejected/assumed-no-fill → the
    filled leg is closed immediately (close-by-position-ticket).
  - Rule v2: per-leg MaxTP/SL latch (`leg_tp/leg_sl`) arms HOLD; otherwise a
    new gap event stacks another hedge pair up to `max_open_positions`.
  - Exit: `combined_gap` — both legs closed when the gap narrows to
    `combined_target_points`; no loss-side pair stop (hedge is held).
- **MLAlpha**: linear scorer (weights hot-loaded JSON or ONNX) over real-time
  features; online learner consumes PnL feedback; A/B auto-promotion;
  periodic model checkpoints.
- **Breakout / Imbalance / Lead-lag / Range-fade / Microprice-reversion /
  VWAP-reversion**: single-venue alpha families. Breakout trades range
  expansion; imbalance takes the heavy side of the depth; lead-lag requires
  the fast venue's lead to persist N slow prints; range-fade and the
  microprice/VWAP reversion families trade stretched price back to the
  reference. All share the spread cap and the exact Px/Lots core.

**Execution algos**: `algo_execution: twap|vwap` splits an entry above
`algo_min_qty_micro` into child market orders (`algo_slices`,
`algo_interval_ms`); each child is watchdog-armed and keeper-registered.

## 4. Execution venues

`IOrderVenue`: `stub` (offline), `FixOrderSession` (FIX 4.4 35=D/35=8),
`CTraderSpotSession` (OpenAPI protobuf/TLS), `FixOrderSession` cFIX flavour,
`EaOrderVenue` (MetaTrader EA bridge: MT5 `connectors/mt5/` or MT4
`connectors/mt4/`, one per broker/account), plus `MultiVenueExecutor`
dispatching by `venue_id` and draining reports.

EA wire (line protocol over loopback TCP):

```
engine→EA:  ORDER|<id>|<BUY|SELL>|<SYMBOL>|<lots>|<close_position_ticket>
            ORDER|<id>|...|POLICY|<magic>|<comment|->|<fill>|<dev>|<ttl_ms>
                  [|<type>|<price>]                  (S11, only when configured)
EA→engine:  REPORT|<id>|<FILLED|PARTIAL_FILL|REJECTED|NEW|CANCELLED>
                   |<lots>|<price>|<ticket>[|<position_lots>]
engine→EA:  AUDIT|<symbol>            (watchdog/recovery probe)
EA→engine:  POS|<ticket>|<0|1>|<lots>|<price>|<symbol>   (one per position)
            AUDITEND|<symbol>|<count>|<net>
engine→EA:  SPEC|<symbol>             (S12 broker contract spec)
EA→engine:  SPEC|<symbol>|<digits>|<point>|<min>|<max>|<step>|<stops>|<freeze>|<modes>
engine→EA:  CANCEL|<id>               (resting order cancel)
engine→EA:  PROTECT|<ticket>|<sl_price>|<tp_price>       (S8 broker bracket)
EA→engine:  PROTECTED|<ticket>|<sl>|<tp>
            PROTECTFAIL|<ticket>|<err>|<sl>|<tp>
engine→EA:  LIST|SYMBOLS             (Market Watch names for the UI picker)
EA→engine:  SYMBOL|<name>             (one per visible symbol, <= 11 chars)
            SYMBOLEND|<count>
EA→engine:  AUTH|<token>              (first line when InpAuthToken set)
```

`LIST|SYMBOLS` is additive: an EA built before it ignores the verb, and the
engine then publishes no list for that venue (`complete=0`). The engine exposes
the per-venue rows through the additive `hft_ui_symbols_v1` mapping (magic
`USM1`), so the Strategy Trading panel offers the terminal's real names
(`XAUUSDs`, `EURUSD.ecn`, `EURUSD.p`) instead of a guessed suffix. The config
`symbols` list stays as the fallback.

Close semantics: any command with `position_ticket>0` closes that exact
position (the EA derives the direction from the position) — mandatory on
hedging accounts where an opposite order would open a new position.

Venue answers that only the terminal knows are reported back, never inferred:
`REPORT|<id>|...|<position_lots>` carries the broker's remaining volume
(`-0.02` = ticket gone, `0.00` = flat), `SPEC` carries broker digits/point/
stops/fill modes, and `PROTECTED`/`PROTECTFAIL` carry the real bracket
outcome — `protect_position()` returning true only means the frame was
written. On MT4 a hedging partial close moves the remainder to a new broker
ticket; the EA aliases the engine's logical ticket to it and `AUDIT` maps it
back, while a terminal restart simply lets recovery adopt broker tickets.


## 5. Risk & safety gates

- 4 ordered checks: daily-loss breaker → net position cap → hourly order rate
  → minimum order spacing.
- Spread filter per symbol, per-engine staleness gate (fresh venue set),
  startup readiness gate (feeders + executors connected, cooldown),
  `max_open_positions` (stack cap), hedge gate (twin flat/busy).
- Exact arithmetic: `Px` @1e-8, `Lots` @1e-2; realized P&L from integer
  price differences; no float on the order/position path.

## 6. Crash recovery (P0)

- **OrderReaper**: every send is armed (`id, symbol`). On REPORT deadline
  (5 s) → `Probe` (engine sends `AUDIT|symbol`); after a 3 s grace →
  `AssumeNoFill`: synthetic REJECTED clears the keeper gate, stalled hedge
  legs are discarded. No order can wedge an entry gate forever.
- **PositionJournal** (`state/positions.journal`): append-only records
  `O|sym|ticket|side|lots|price|ts` on entry fills and
  `C|sym|ticket|ts` on confirmed closes; torn trailing lines are ignored.
- **Startup reconciliation**: if the journal has open tickets, entries are
  gated. Once all venues are connected the engine requests an AUDIT per
  symbol and applies the plan:
  - `adopt` — ticket in journal AND terminal: rebuild keeper + `open_pos`
    at the reported open price (exits/tpsl work again);
  - `close_unknown` — terminal ticket missing from the journal (REPORT lost):
    engine sends a close-by-ticket immediately;
  - `drop_stale` — journal ticket absent at the terminal: journal closed.
  Entries enable only after `RECOVERY done` (see runbook for log lines).

Known limitation: TwoLeg pair state (locked entry gap) is not restored for
adopted legs; per-leg TP/SL exits remain active and operators should verify
the pair on the audit trail after recovery.

## 7. UI bridge v2

One fixed shared-memory allocation, three zones:

1. **Snapshot** — seqlock POD `UiSnapshot` published ~100 ms (metrics,
   per-symbol slots, processor block; the publisher prefers an engine with
   open positions or an armed pair, else the first engine — live gap while
   flat).
2. **Audit ring** — 4096 `UiAuditEvent` slots; UI keeps its own cursor and
   surfaces drop counts; on attach it replays the latest backlog.
3. **Command ring** — UI→engine (`StrategyStart/Stop`, `FlattenAll`,
   `PauseEntries/ResumeEntries`, `EngineShutdown`); the engine drains one
   command per loop and breaks before the next trading step on a shutdown
   request; a UI restart rewind is detected and re-synced. A `StrategyStart`
   or `StrategyStop` addressed to one leg of a pair (`twoleg`, hidden or
   multi-leg tabs sharing the same symbol) is applied to every leg: one
   Processor button starts/stops the whole hedge, like the OneLeg button.
   The v3 per-tab Start/Stop shares that scope; Pause/Resume stay per-tab.

Additive mappings sit next to v2 without changing it:

- `hft_ui_bridge_v3` — per-instance rows (state, symbol, venue, P&L) plus a
  fixed command ring for tab-level Start/Stop/Pause/Resume/Save/Load/Clone/
  Flatten; an old UI ignores it and a new UI degrades to v2.
- `hft_ui_trades_v1` — confirmed-close journal for Orders/Audit.
- `hft_ui_symbols_v1` — last Market Watch answer per executor venue
  (`venue_id`, names, complete flag, active wire symbol). The UI falls back
  to the config list and says the live list is unavailable when a venue has
  not answered.

## 8. Persistence & observability

- `TickWriter`: append-only `TFW1` binary, 64-byte records (ns timestamps,
  venue, symbol, Px bid/ask, sizes) — importable to kdb/ClickHouse; I/O on
  a buffered stream, flushed periodically.
- Prometheus HTTP: counters/gauges for ticks, orders, fills, rejects, risk
  rejects, stale gates, feed latency (avg/max), per-symbol net/realized,
  ML online updates/promotions/checkpoints. Loopback bind, optional bearer
  token (`METRICS_TOKEN`).
- Structured console log lines: `OPEN/MIRROR/EXEC/CLOSE/REVERT/PAIR/HOLD/
  SKIP/REJECT/WATCHDOG/RECOVERY/SYSTEM`. The UI audit ring mirrors them.

## 9. Security posture

- Secrets never in repo configs: env vars only (`CFIXAPI_PASSWORD`,
  `HFTFEED_PASSWORD`, `CTRADER_*`, `EA_AUTH_TOKEN`, `METRICS_TOKEN`) or the
  DPAPI-encrypted named profiles outside the repo
  (`%LOCALAPPDATA%\hft-platform\profiles\{mt5,ctrade}\<name>.json`). The
  legacy `connections.json` store is still read. Engine argv carries profile
  names, never passwords.
- EA listener binds `127.0.0.1`; optional `EA_AUTH_TOKEN` — the EA sends
  `AUTH|token` after connect, the engine drops unauthenticated traffic.
- Metrics binds `127.0.0.1`; optional `Authorization: Bearer` token.
- TLS (vendored mbedTLS) for cTrader OpenAPI; cFIX quote
  proven on plain 5201 (SSL 5211 supported by config); hftfeed plain TCP
  per provider (trial postponed). The EA bridge is plaintext but loopback-only
  plus `EA_AUTH_TOKEN`; neither MQL5 nor MQL4 sockets expose a TLS API, so TLS
  there would need an external terminator.
- Tick archive at rest: optional TFWE v2 (AES-256-CTR + HMAC-SHA256), key
  wrapped with DPAPI (`state/ticks.key`), tamper-evident per record.

## 10. State files

```
state/positions.journal   append-only open/close ticket journal (P0)
state/orders.journal      S/R order lifecycle journal (supervisor/forensics)
state/heartbeat           engine liveness (ts_ns, uptime_ns), 1 s cadence
ticks/TFW1.tfx            binary tick archive (optional)
logs/*.log                engine/UI console captures (operator-managed)
%LOCALAPPDATA%\hft-platform\profiles\*\*.json   named DPAPI profiles
%LOCALAPPDATA%\hft-platform\connections.json      legacy DPAPI store (still read)
%LOCALAPPDATA%\hft-platform\engine_ui_last.log   UI-spawned engine stdout/stderr
```

Back up `state/positions.journal` before manual interventions; it is the
engine's own book for reconciliation.