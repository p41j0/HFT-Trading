# Runbook — hft-platform operations

Operational procedures for the Windows deployment: build, start order, EA
attachment, tokens, incident playbooks and crash recovery. Commands assume
`C:\workspace\hft-platform` and the MSVC build directory
`build_release\Release`.

## 1. Prerequisites

- MT5 terminals logged in manually (TradeQuo `TradeQuo-Demo`, IC Markets
  `ICMarketsSC-Demo`) — MT5 credentials are never stored by the engine.
- Both terminals: **Algo Trading ON** and `127.0.0.1` whitelisted
  (Tools → Options → Expert Advisors → add `127.0.0.1`).
- EAs compiled in MetaEditor and attached:
  - `MqlPriceFeeder.mq5` on the traded chart (symbol must be EXACTLY what the
    engine config uses, e.g. `XAUUSDs` on TradeQuo — note the broker suffix).
  - `MqlTradeExecutor.mq5` on the same chart (same symbol; it uses
    `InpSymbolOverride` only if you intentionally trade a different symbol).
- Secrets via environment (never in repo configs):

| Env var | Used by |
|---|---|
| `CFIXAPI_PASSWORD` | cFIX quote/trade sessions (IC Markets FIX API) |
| `HFTFEED_PASSWORD` | hftfeed fast leg (trial postponed) |
| `CTRADER_CLIENT_SECRET` / `CTRADER_ACCESS_TOKEN` | cTrader OpenAPI |
| `EA_AUTH_TOKEN` | EA bridge enforcement (`AUTH|token`); empty = off |
| `METRICS_TOKEN` | Prometheus bearer token; empty = open (loopback only) |

- Optional alternative to env: the UI **Connections** tab saves named
  MT5/cTrade profiles under `%LOCALAPPDATA%\hft-platform\profiles\` with
  DPAPI-encrypted passwords. START TRADING launches the engine with profile
  names; the engine decrypts at startup and reads port/CompID values. The
  legacy `connections.json` store is still read when present.

## 2. Build & test

```bat
cd /d C:\workspace\hft-platform
cmake -S . -B build_release -G "Visual Studio 17 2022" -A x64
cmake --build build_release --config Release
build_release\Release\hft_tests.exe          rem run from REPO ROOT (models/)
build_release\Release\hft_tests_roadmap.exe  rem recovery suite
```

## 3. Startup order

Two supported paths. Never run two engines on the same bridge namespace.

### A. One entry point: `hft_ui.exe` + START TRADING (recommended)

1. Open both MT5 terminals and verify the EAs show `CONNECTED`.
2. From `build_release\Release`, in the same PowerShell that has
   `EA_AUTH_TOKEN` / `METRICS_TOKEN` (optional), run `hft_ui.exe`. The child
   inherits that environment. Do not start `hft_mvp.exe`.
3. **Connections -> MT5 -> `+`**: Profile name, Feeder port, Executor port,
   Login/Password/Server (terminal reference), **Save**.
4. **Connections -> cTrade -> `+`**: Profile name, Host name, Port,
   Password, SenderCompID, TargetCompID, SenderSubID, **Save**.
5. **Connections -> Strategy Trading**: `OneLeg` (MT5 A + cTrade) or
   `TwoLeg` (MT5 A + MT5 B), select the saved profiles, config JSON, then
   **START TRADING**.
6. Verify (same list as B below). The UI attaches to the child engine within
   ~500 ms; closing the UI does not stop that engine.

### B. Engine-first CLI

1. Open both MT5 terminals; verify EAs show "CONNECTED" in their Experts log
   (they retry every second; they need the engine listener, so order 2 first
   is also fine — the EAs self-heal).
2. Start the engine from `build_release\Release` (relative font/assets and
   `ticks/` paths depend on CWD):

```bat
cd /d C:\workspace\hft-platform\build_release\Release
set CFIXAPI_PASSWORD=****
set EA_AUTH_TOKEN=****        rem optional; must match EA input InpAuthToken
set METRICS_TOKEN=****        rem optional
hft_mvp.exe --config=..\..\config\oneleg_xauusd.json --check-config
hft_mvp.exe --config=..\..\config\oneleg_xauusd.json > ..\..\logs\run.log 2>&1
```

`--check-config` is a preflight: it prints CWD, resolved config/risk paths,
mode, venues, EA ports, risk limits and the effective UTC entry schedule,
then exits **before** any socket or thread is opened (never prints passwords).
Exit `0`
means the file loaded; exit `2` means an explicitly supplied `--config` path
was missing/empty or an enabled `schedule_*` block was invalid.
An explicit bad path is now fatal by design — the engine no longer falls back
to replay/stub defaults, because that leaves `20003`/`21003` unbound and the
EA fails with `5272`.

Named profiles can replace the credential env vars (their password wins
over `CFIXAPI_PASSWORD`; env is the fallback when the profile password is
empty):

```bat
hft_mvp.exe --config=..\..\config\oneleg_xauusd.json ^
  --mt5-profile-a="TradeQuo A" --ctrade-profile="ICM cFIX"
```

`--mt5-profile` is an alias for A; TwoLeg uses `--mt5-profile-a`
and `--mt5-profile-b`. `--check-config` prints the selected profile lines
with `password=present|missing`, never the value.

Relative paths resolve against the **CWD**, not the exe:

| CWD | `--config` |
|---|---|
| repo root | `config\oneleg_xauusd.json` |
| `build` | `..\config\oneleg_xauusd.json` |
| `build\Release` | `..\..\config\oneleg_xauusd.json` |
| `build_release\Release` | `..\..\config\oneleg_xauusd.json` |

Running from `build\Release` with `..\config` looks for
`build\config\oneleg_xauusd.json`, which does not exist.

3. Start `hft_ui.exe` before or after the engine. Its bridge readers retry
   every 500 ms, so a UI-first launch attaches without a restart:

```bat
hft_ui.exe
```

4. Verify:
   - Engine log: `SYSTEM ready — cooldown Ns` then `SYSTEM entries ENABLED`.
   - UI title pill: **ENGINE LIVE**; Dashboard ticks increase.
   - If the journal had open tickets: `RECOVERY ...` lines appear and entries
     stay gated until `RECOVERY done` (see §6).
   - `ea audit :21003 <SYM>|<count>|<net>` appears periodically — this is the
     terminal ground truth used for reconciliation.

Example configs: `config/oneleg_xauusd.json` (cFIX fast + TradeQuo MT5 slow),
`config/twoleg_live.json` (two MT5 brokers, hedge pairs).

## 3b. Supervisor & persistence

- `tools/run_supervisor.ps1` starts the engine (and optionally the UI),
  restarts it after a crash/exit (5 s backoff, max restarts), rotates
  `logs/engine.log` by size and restarts when the heartbeat file is stale:

```powershell
powershell -ExecutionPolicy Bypass -File tools
un_supervisor.ps1 ^
  -Config config\oneleg_xauusd.json -Engine build_release\Release\hft_mvp.exe ^
  -Ui build_release\Release\hft_ui.exe
```

- Config for supervision: `"heartbeat_path": "state/heartbeat"` (engine writes
  `<ts_ns> <uptime_ns>` every second), `"journal_orders_path":
  "state/orders.journal"` (S/R order-lifecycle records). Both under `state/`
  (gitignored — never commit state files).
- Entry order types: `"entry_order_type": "market|limit|stop|postonly"` and
  `"entry_limit_offset_points"` (limit uses a better price, stop a worse one).
  The watchdog cancels resting limit/stop orders that do not report in time.
- Risk suite env/config: `"max_drawdown_pct"`, `"max_vol_points"`,
  `"max_notional"` (0 = off). Metrics `/metrics` adds `hft_slippage_avg_points`,
  `hft_slippage_fills_total`, `hft_unrealized_pnl`, `hft_var99`.

## 4. EA ports & symbols

| Terminal | EA | Port | Config key |
|---|---|---|---|
| TradeQuo (broker A / slow leg) | MqlPriceFeeder | 20003 | `slow_tcp_port` |
| TradeQuo | MqlTradeExecutor | 21003 | `ea_port` |
| IC Markets (broker B / twoleg) | MqlPriceFeeder | 20004 | `legb_tcp_port` |
| IC Markets | MqlTradeExecutor | 21004 | `ea_port_b` |

- Feeder sends the CHART symbol name. TradeQuo gold is `XAUUSDs`; use the
  exact name in `"symbols"` (or map it with `"symbol_map": "FROM=TO"`).
- One feeder + one executor per terminal; a second EA on the same port is
  rejected loudly (`SECOND EA rejected`).

## 5. Daily operation (UI)

- **Connections -> MT5 / cTrade** - named profile manager. `+` creates a
  draft, **Save** writes it, **Delete** (confirmed) removes it. Saved names
  are listed on the right and load with one click. Password fields are DPAPI
  outside the repo; FIX 4.4 is read-only and postponed.
- **Strategy Trading -> START TRADING** - choose OneLeg (cTrade + MT5 A) or
  TwoLeg (MT5 A + B), the saved profile names, the config JSON, then start.
  The UI launches `hft_mvp.exe` hidden as its child; engine argv carries an
  absolute config path and profile names, never a password. Output goes to
  `%LOCALAPPDATA%\hft-platform\engine_ui_last.log`. START locks while a child
  or fresh snapshot exists. Closing the UI does not stop the engine; there is
  no Stop-engine button.
- **STOP <engine>** — stop new entries for that engine; exits continue.
  **START** resumes. Every command is echoed in the Audit tab.
- **Pause entries / Resume entries** — global entry gate.
- **FLATTEN ALL** — red button; first click arms for 5 s, the label becomes
  `CONFIRM FLATTEN ALL (n)` with countdown, second click sends, **Esc** (or
  leaving Processors) cancels. Closes EVERY open ticket at both brokers via
  close-by-position. **FLATTEN PAIR <symbol>** is the targeted form: in a
  twoleg hedge it closes both legs of that symbol (never one leg). A targeted
  flatten for an engine that no longer exists = no-op + audit line (never
  widens into an all-engine flatten).
- **Workspace** (UI-P1/P2) — per-processor read-only analysis: FAST/SLOW
  comparator, 10 Hz price/gap chart (Hold/Reset), audit-derived Orders/Log, raw
  Debug, and the UTC **Schedule** view. No order, pause or flatten control
  lives there.
- **Schedule** — `CLOSED` / `NEWS BLACKOUT` blocks new entries only; exits
  (TP/SL, holding-time, reaper, watchdog) continue. The view shows the UTC
  window, weekday mask, next boundary and news windows. It cannot edit them:
  change `schedule_*` in config and restart. `SCHEDULE MAPPING OFF` means the
  engine build predates the gate (or the mapping is absent); it does **not**
  mean entries are open.
- **Backtester** — `RUN ISOLATED BACKTEST` spawns `hft_backtest.exe` (separate
  hidden process, no UI bridge, no second `hft_mvp`) with stdout/stderr captured
  to `%LOCALAPPDATA%\hft-platform\backtest_last.log`. Inputs: config + one or
  more `.tfx`, S20 provider `.ticks`, or directories of them, separated by
  `;`. Trace inputs are merged on the host receive clock. The child's CWD is
  `%LOCALAPPDATA%\hft-platform\backtest` (reports in `state\reports\`). STOP
  kills only that child.
- **Options** — UI presets Trade/Analyse/Debug, default start tab, Workspace
  view, chart window/hold, and backtester paths. Stored in
  `%LOCALAPPDATA%\hft-platform\ui_prefs.ini`; never contains passwords or
  engine config. Presets do not change engine behaviour.
- Watch the audit kinds: `OPEN`, `MIRROR`, `FILL`, `CLOSE`, `PAIR`,
  `REVERT` (orphan protection), `HOLD` (leg MaxTP/SL armed), `SKIP`
  (max position/cooldown), `REJECT` (risk/venue).

## 6. Crash-recovery playbook (P0)

Log lines and actions:

- `WATCHDOG probe order=<id> <SYM>` — REPORT overdue; engine asked the EA for
  an AUDIT snapshot. Usually followed by:
  - `WATCHDOG no-fill order=<id>` — engine assumed the order never filled;
    the entry gate is released. If the terminal actually filled it, the next
    AUDIT shows an unknown ticket and the engine closes it.
  - Or the AUDIT matches a new terminal ticket: the engine treats it as a
    lost REPORT and closes it (close-unknown) for a timed-out entry.
- On restart with open positions:
  - `RECOVERY journal=N open ticket(s)` — entries gated.
  - `RECOVERY adopt <engine> ticket=<t>` — journal+terminal match; the book
    (keeper + open_pos) is rebuilt at the reported open price.
  - `RECOVERY close-unknown t=<t> id=<id>` — terminal ticket the journal does
    not know (lost REPORT): engine sent a close-by-ticket. Confirm with the
    terminal journal and the next `ea audit` count drop.
  - `RECOVERY drop-stale ticket=<t>` — journal ticket absent at the terminal
    (closed externally): journal record closed, nothing else to do.
  - `RECOVERY done <SYM> adopt=.. unknown=.. stale=..` — entries enabled.
- If `RECOVERY` never completes (no AUDIT arrives): check the EA is attached
  and on the correct port; check `ea executor ... EA client connected` and
  that EA Authentication (if `EA_AUTH_TOKEN` set) is matched.
- Manual fallback: in BOTH terminals use **Close All** for the traded symbol,
  verify `ea audit` shows count 0. Only when flat, you may archive the
  journal: stop the engine, move `state/positions.journal` aside (the engine
  will start flat and journal new fills). NEVER delete the journal while
  positions are open — it is the only record for reconciliation.
- Known limit: TwoLeg pair state (locked gap) is not restored for adopted
  legs; per-leg TP/SL still applies. If a recovered hedge is ambiguous,
  FLATTEN ALL and restart clean.

## 7. Incident table

| Symptom | Meaning / action |
|---|---|
| `metrics:` curl 401 | `METRICS_TOKEN` set; send `Authorization: Bearer <token>` |
| `EA AUTH FAILED - disconnecting` | EA `InpAuthToken` != engine `EA_AUTH_TOKEN`; fix and re-attach |
| `connect 127.0.0.1:21003 failed (err 5272)` | no listener. Check the engine log first: `FATAL config: explicit path missing` or `config: … missing or empty — using defaults` means `--config` pointed at a non-existent file from this CWD (run `--check-config`, see §3 table). Then `netstat -ano \| findstr ":20003 :21003"`, ensure one engine, and that EA `InpPort` matches `ea_port`/`slow_tcp_port` |
| err 4014 in EA log | `127.0.0.1` not whitelisted in the terminal |
| `STALE venue data — entries gated` | a required venue has no ticks within `stale_limit_sec`; check feeder/EAs |
| `SKIP max_open_positions reached` | stack cap hit; wait for exits or FLATTEN ALL |
| `REVERT orphan pair ...` | anti-unhedged worked; check both broker journals for the closed leg |
| `REJECT ... min order spacing` | risk spacing (config `min_order_spacing_sec`, compatibility alias `min_order_time_sec` / risk_limits) |
| audit `schedule CLOSED` / `NEWS BLACKOUT` | S20 entry gate is working: new entries are blocked, exits continue. Check `schedule_*` and UTC; not an incident unless the window is wrong |
| UI `SCHEDULE MAPPING OFF` | engine build predates the S20 diagnostics mapping, or no engine is attached. It does not mean entries are open; check the engine log/`--check-config` |
| Backtester exits non-zero | captured output in the tab and `%LOCALAPPDATA%\hft-platform\backtest_last.log`; validate config and tick paths (TFW1 `.tfx` or S20 HFTTICK1 `.ticks`; directories are scanned non-recursively). Exit `1` = no usable ticks matched `symbols`, exit `2` = config/input/report error. Zero trades with a clean exit is a valid result |
| AUDIT count != engine book | run recovery: restart the engine (journal + AUDIT reconcile) |

## 8. Metrics & logs

```bat
curl -H "Authorization: Bearer %METRICS_TOKEN%" http://127.0.0.1:9095/metrics
curl -H "Authorization: Bearer %METRICS_TOKEN%" http://127.0.0.1:9095/         rem HTML
```

Engine stdout/log captures live in `logs/` (operator-managed); the UI Audit
tab mirrors engine events via shared memory. Tick archive: `ticks/*.tfx`
(TFW1). Scan a file with `python tools/scan_tfx.py <file.tfx>`.

## 9. Shutdown

1. UI: **FLATTEN ALL** if positions are open (double-confirm), or STOP the
   engines and let exits run.
2. Verify `ea audit` count 0 in both terminals.
3. Stop the engine (Ctrl-C / taskkill), then close the UI and terminals.
4. Keep `state/positions.journal` — it is empty (all closed) or will be
   reconciled on the next start.

## 10. Secrets hygiene

- Never paste passwords into config files, code, commits or chat logs that
  are archived. Use env vars or the DPAPI Connections store.
- The Connections store file may be committed by mistake if copied into the
  repo; it lives in `%LOCALAPPDATA%` by design — do not copy it into the tree.
- Named profiles live under `%LOCALAPPDATA%\hft-platform\profiles\`; keep
  them out of the repo and backups that are not DPAPI-bound. Engine argv has
  the profile name only. `--check-config` reports `password=present|missing`,
  never the value.
- The MT5 profile password is a terminal reference only; the engine never
  receives it. Keep the actual MT5 login in the terminal.
- Rotate `EA_AUTH_TOKEN` / `METRICS_TOKEN` per deployment; they are local
  loopback guards, not a substitute for TLS on untrusted networks.

## 10b. DPDK bare-metal checklist (#9)

Software path is complete and verified on Linux (WSL2 af_packet). Hardware
bring-up still requires a bare-metal host; nothing in the repo needs changing:

1. Hugepages: `echo 2048 > /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages`
   (or 1G pages). Verify `grep Huge /proc/meminfo`. Use `--no-huge` only for
   VMs/dev (the engine logs `hugepages=no` when present).
2. Bind the NIC to a poll-mode driver: `dpdk-devbind.py --bind=vfio-pci <PCI>`
   (or `uio_pci_generic`); enable VT-d/IOMMU for vfio.
3. NUMA: confirm the NIC socket equals the core socket; the engine prints
   `dpdk: ... lcores=N socket=S`. Pin the process/lcores to that socket.
4. EAL args: set `dpdk_eal_args` in the config (overrides
   `HFT_DPDK_EAL_ARGS`, e.g. `-l 0-1 -n 4 --huge-dir=/dev/hugepages`).
5. Hardware timestamping: not yet wired into `DpdkSource` (RX timestamp
   offload requires a timestamp-capable NIC + mbuf dynfield extraction). The
   engine continues to use the feed's exchange tag for latency; treat this as
   the remaining #9 hardware item.
6. Validate with the DPDK testpmd first, then run `hft_mvp` in `dpdk` mode and
   watch `ticks pushed/popped` plus `dpdk: port N ready ...`.

## 11. Current limitations (see README roadmap)

- CI runs on GitHub Actions (.github/workflows/ci.yml): Windows MSVC + Linux,
  ASan/UBSan, coverage gate, lost-REPORT chaos scenario, FIX fuzz smoke.
- Tick archive can be encrypted (`"persist_encrypt": true`, key at
  `state/ticks.key` DPAPI-wrapped, format TFWE v2 AES-256-CTR+HMAC).
- EA bridge TLS is NOT possible with MQL5 sockets (client-only plaintext
  API). Compensating controls: 127.0.0.1 bind + EA_AUTH_TOKEN; for stronger
  isolation use OS-level IPsec/firewall or a TLS-capable bridge.
- Backtester: `hft_backtest <config> <file_or_dir> ...` supports momentum/meanrev
  one-leg and `twoleg` / `oneleghidden` / S14 `multileg` pairs. Inputs are TFW1
  `.tfx`, S20 provider `.ticks`, or a directory of them; trace input is merged
  on the host receive clock. It is a research simulator, not a live-feed
  substitute: S12 broker specs, fill modes/partial fills, S7 reconciler and the
  S20 entry gate are not modelled.
- Multi-venue execution limited to configured EA venues (2 in twoleg +
  cFIX/cTrader paths); SOR/VaR/MiFID tooling are roadmap items.