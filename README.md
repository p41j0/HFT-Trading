# HFT Platform — Phase 1 (MVP)

C++20 implementation of **Phase 1 (MVP)** from the strategic plan
(`/workspace/prompts/westernpips-hft-strategic-plan.md`): the full trading
loop — *market data -> strategy -> risk -> execution* — wired end-to-end.

**2-leg architecture (live):**

- **Fast leg**: hftfeed.com FIX 4.4 Top-of-Book (Level 1) over plain TCP
  (`FixMarketDataSession`: Logon 35=A with 141=Y reset, subscribe 35=V with
  264=1 top of book, 35=W snapshots, heartbeats + TestRequest echo).
- **Slow leg**: MT5 broker quotes fed by the MQL5 EA connector
  (`connectors/mt5/MqlPriceFeeder.mq5` -> platform `TcpSource`).
  cTrader Open API is specced in `connectors/ctrader/README.md`.
- **Offline**: deterministic replay (`data/*.fix`) and UDP modes for CI.

Strategy defaults mirror the Westernpips Private 7 `main.xml` sample:
EURUSD, 1LEG momentum arbitrage, MinimumLevel 25 pts, MaxSpread 20 pts,
Market FOK, lot 0.01, MinOrderTimeSec 120, FixTP 1 / FixSL 7.

## Layout

    CMakeLists.txt                  build targets: hft_core, hft_mvp, hft_tests
    include/hft/
      types.hpp                     TickData, Side, Nanos (POD hot-path types)
      market_data.hpp               TickBuffer (SPSC), FixMarketDataParser (flat +
                                    hftfeed 35=W group), Replay/UDP/TCP sources
      fix_session.hpp               FixCodec (frame/checksum), FixSessionConfig,
                                    FixMarketDataSession (hftfeed L1 session)
      tls_socket.hpp                TlsSocket (pimpl; mbedTLS backend)
      ctrader_session.hpp           ProtoCodec, framing, CTraderSpotSession
                                    (spots + market orders, IOrderVenue)
      fix_order_session.hpp         FixOrderSession: Logon 35=A, NewOrderSingle
                                    35=D (FOK), ExecutionReport 35=8 (IOrderVenue)
      strategy.hpp                  Signal, IStrategy, MomentumArbitrageStrategy
      risk.hpp                      RiskLimits, RiskManager
      position.hpp                  PositionKeeper: report-driven position truth,
                                    cumulative (FIX) vs incremental (cTrader)
      execution.hpp                 OrderRequest, ExecutionReport, IOrderVenue,
                                    MarketFokGateway (stub)
      config.hpp                    AppConfig + flat-JSON loader
    src/                            implementations (one file per component;
                                    tls_schannel.cpp kept unused for MSVC builds)
    connectors/mt5/MqlPriceFeeder.mq5  MT5 EA slow-leg price feeder (TCP)
    connectors/ctrader/README.md       cTrader connector — implemented & verified
    third_party/mbedtls/            vendored mbedTLS 3.6.2 (+ ca-bundle.crt)
    config/mvp_config.json          run parameters (mode: replay | udp | hftfeed |
                                    ctrader | ctrader-demo)
    config/risk_limits.json         risk manager limits
    data/*.fix                      sample replay feeds (fast + slow venue)
    tests/test_core.cpp             dependency-free unit checks (8 suites)

## Build

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build

or compile directly (verified with zig 0.17 `zig c++`, works with MinGW gcc):

    zig c++ -std=c++20 -O2 -Wall -Wextra -Iinclude \
        src/market_data/*.cpp src/strategy/*.cpp src/risk/*.cpp \
        src/execution/*.cpp src/config/*.cpp tests/test_core.cpp \
        -o build/hft_tests.exe -lws2_32

## Run

    ./build/hft_tests    # unit checks; exit code 0 = all passed
    ./build/hft_mvp      # replay mode (run from the project root)

Modes (`"mode"` in `config/mvp_config.json`):

- `replay` — deterministic offline run over `data/*.fix` (CI-safe).
- `hftfeed` — fast leg = hftfeed FIX 4.4 (set `hftfeed_sender_comp_id` +
  `hftfeed_username` from the portal; password via env `HFTFEED_PASSWORD`,
  never in config files); slow leg = MT5 EA feeder on `slow_tcp_port`.
- `cfix` — fast leg = cTrader FIX API quote connection (L1 spot; the
  arbitrage gap fires REAL orders through the trade connection when
  `order_venue: "cfixapi"`); slow leg = MT5 EA feeder.
- `cfix-demo` — fast leg = replay, slow leg = live cFIX quotes: used to
  verify the live order cycle end-to-end (VERIFIED against
  `demo.cfixapi.com` IC Markets demo: order 35=D → NEW (721 pos id) →
  FILLED → TP close → FILLED → realized P&L, all report-driven).
- `truefx` — fast leg = TrueFX free live feed (HTTPS poll; anonymous =
  delayed snapshot ~minutes, registered = real-time via env
  `TRUEFX_PASSWORD`); slow leg = MT5 EA feeder.
- `truefx-demo` — **fully free independent 2-leg**: fast = TrueFX, slow =
  live cFIX quotes (both free, no replay).
- `ctrader` — fast leg = hftfeed, slow leg = cTrader Open API (TLS+protobuf,
  secrets via env `CTRADER_CLIENT_SECRET` / `CTRADER_ACCESS_TOKEN`).
- `ctrader-demo` — fast leg = replay, slow leg = cTrader (connector test).
- `udp` — raw per-venue UDP listeners (ports 20001/20002).

Observability (`config/mvp_config.json`):

- `"metrics_port": 9095` — Prometheus text exposition at
  `http://localhost:9095/metrics` (0 = disabled).
- `"persist_ticks": true` — binary tick log under `ticks/` (config
  `ticks_dir`); record = 64-byte fixed struct (u64 recv/exch ns, u32 venue,
  char[12] symbol, i64 Px bid/ask, f64 sizes) + "TFW1" header.

cTrader FIX API (`cfix*` config keys): password via env `CFIXAPI_PASSWORD`.
Venue quirks handled: tag 21 rejected (omit), 59 deprecated (omit), tag 38
in base-currency units (1 lot = 100000), tag 721 PosMaintRptID required to
close positions on hedged accounts (captured from the fill's ExecutionReport),
265=1 MDUpdateType required on MarketDataRequest, `35=j` BusinessMessageReject
and `35=3` SessionReject are logged.

Order execution — `"order_venue"` in `config/mvp_config.json`:

- `stub` (default) — offline synthetic fills, CI-safe.
- `ctrader` — market orders routed into the authenticated cTrader session
  (`ProtoOANewOrderReq` 2106; fills arrive as `ProtoOAExecutionEvent` 2126);
  requires a `ctrader`/`ctrader-demo` mode for the session.
- `fix` — FIX 4.4 `NewOrderSingle` (35=D, 40=1 Market, 59=4 FOK) with
  ExecutionReport (35=8) parsing; configure `orderfix_host/port/
  sender_comp_id/username` + env `FIXORDER_PASSWORD`.

TLS: vendored mbedTLS (see `third_party/`); CA bundle defaults to
`third_party/ca-bundle.crt` (override via env `HFT_CA_BUNDLE`); run from the
project root or set the env var.

Expected replay session: the fast venue spikes ~70 pts above the stale slow
quotes -> OPEN BUY 0.01 on the slow venue -> the slow venue catches up ->
CLOSE at TP -> later re-entries are REJECTED by MinOrderTimeSec (120 s).

## Mapping to the strategic plan (Phase 1 targets)

| Plan component         | Target                     | Implementation                                     |
|------------------------|----------------------------|----------------------------------------------------|
| Market Data Handler v1 | < 500 ns ingest-to-queue   | `TickBuffer` SPSC + `FixMarketDataParser` (L1)     |
| FIX 4.4 session (fast) | hftfeed Top of Book        | `FixMarketDataSession` (logon/subscribe/heartbeat) |
| Strategy Engine v1     | momentum/cross-venue arb   | `MomentumArbitrageStrategy` (1LEG, main.xml params) |
| Risk Manager v1        | P&L / position / rate      | `RiskManager` (4 ordered checks)                   |
| Execution Engine v1    | FIX gateway, < 5 us RTT    | `IOrderVenue`: stub / `FixOrderSession` (35=D) / cTrader orders (2106) |
| Position truth         | fills, not sends           | `PositionKeeper`: report-driven, cum/incr fills    |
| Fixed-point pricing    | exact, deterministic       | `Px` int64 @ 1e-8, `Lots` micro-lots @ 1e-2; wire strings parsed to Px WITHOUT strtod; SpotEvent x1000 exact |
| Feed hardening         | plan Risk 2 (gaps/stale)   | `FixSeqTracker` (gap -> ResendRequest, dup drop) + per-venue staleness gate (`stale_limit_sec`) + feed-latency stats |
| **Multi-symbol**       | plan §2 Phase 2            | `symbols` CSV config; per-venue multi subscribe (FIX 146=N repeated 55, TrueFX multi-pair, cTrader repeated symbolId); per-symbol `SymbolEngine{IStrategy, PositionKeeper, RiskManager}`; `StrategyScheduler` routes ticks + priority round-robin drain; per-symbol risk caps; global daily-loss breaker; orders 721 per position |
| **Strategy Engine v2** | plan §2 Phase 2            | Three strategies: momentum (1LEG arb), meanrev (rolling-mean deviation, exit-at-mean), `MlAlphaStrategy` (linear scorer over real-time features; model hot-loaded from flat JSON, ONNX upgrade path documented); per-symbol selection & overrides via config keys |
| **Persistence**        | tick log (kdb/CH-importable) | `TickWriter`: binary append-only, header "TFW1" + 64-byte records (recv/exch ns, venue, symbol, Px bid/ask, sizes); dir `ticks/` (config `ticks_dir`), enable `persist_ticks: true` |
| **Metrics**            | Prometheus pull            | `MetricsServer`: HTTP /metrics (Prometheus text), atomic snapshot (no hot-path locks): ticks/orders/fills/rejects/risk-rejects/stale-gated/feed-latency avg+max + per-symbol net-lots/realized/orders/fills; `metrics_port` (0 = off) |
| **TrueFX adapter**     | free live FX feed          | `TrueFxSource`: HTTPS (TLS keep-alive, port 443), CSV 9-field big-figure+pip parse (EXACT), dup-snapshot suppression. **Anonymous = delayed snapshot** (~1 update/minutes); register free at truefx.com for real-time (env `TRUEFX_PASSWORD`) |
| Slow-leg connectors    | MT4/MT5, cTrader           | `TcpSource` + MQL5 EA; cTrader implemented (TLS)   |
| Kernel bypass          | < 100 ns/packet            | `UdpSource` placeholder -> `DpdkSource` (Linux)    |

## Feed providers: FixSim vs hftfeed (different roles)

- **hftfeed.com** — LIVE low-latency multi-venue tick feed (Equinix LD4
  London, ~80 us routed-to-sent, FIX 4.4 over plain TCP, 45 symbols,
  numeric keys EURUSD=1013). Plan ~$300/mo rising to $499 (Nov 2026),
  $50 24h trial. **This is the production fast leg.**
- **fixsim.com** — FIX protocol TESTING simulator (web-based, FIX 4.0-5.0
  SP2): a scripted counterparty that answers logons/orders with fills,
  partials, rejects on demand. Free sandbox + 7-day trial. **This is a
  QA/CI tool**, not a feed — ideal to exercise edge cases deterministically
  (rejects, partials, session rejects) without touching a live venue.
- We already have a free live test venue: the cTrader FIX API demo
  (`cfix-demo` mode), which is verified end-to-end.

## Next implementation steps (in order)

1. TrueFX approval -> set env `TRUEFX_USER`/`TRUEFX_PASSWORD` -> real-time
   independent fast leg in `truefx-demo`/`truefx` modes (adapter ready).
2. Strategy Engine expansion (plan §2 Phase 2): per-symbol parameter sets,
   additional strategies (mean reversion / market making), ML alpha (ONNX).
3. `DpdkSource` backend (Linux, DPDK 23.11, hugepages, NUMA pinning) plus
   hardware timestamping (Solarflare / Mellanox).
