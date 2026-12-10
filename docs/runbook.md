# Runbook — hft-platform operations

Operational procedures for the Windows deployment: build, start order, EA
attachment, tokens, incident playbooks and crash recovery. Commands assume
`C:\workspace\hft-platform` and the MSVC build directory
`build_release\Release`.

## 1. Prerequisites

Instalasi VPS dari nol (paket portable ke `C:\hft`): lihat
[`docs/install-vps-c-hft.md`](install-vps-c-hft.md).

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
build_release\Release\hft_tests_provider.exe  rem S2 registry + Start gate
build_release\Release\hft_tests_roadmap.exe   rem recovery suite
```

## 3. Startup order

Two supported paths. Never run two engines on the same bridge namespace.

### A. One entry point: `hft_ui.exe` + START TRADING (recommended)

1. Open both MT5 terminals and verify the EAs show `CONNECTED`.
2. From `build_release\Release`, in the same PowerShell that has
   `EA_AUTH_TOKEN` / `METRICS_TOKEN` (optional), run `hft_ui.exe`. The child
   inherits that environment. Do not start `hft_mvp.exe`.
3. **Connections -> MT5 -> `+`**: Profile name, Feeder port, Executor port,
   Login/Password/Server (terminal reference), **Save**. Repeat under
   **Connections -> MT4** only if leg A/B is an MT4 terminal. The MT4 bridge
   has demo acceptance for attach/quote/fill/PROTECT/STOP; terminal login and
   broker account type still stay in the terminal.
4. **Connections -> cTrade -> `+`**: Profile name, Host name, Port,
   Password, SenderCompID, TargetCompID, SenderSubID, **Save**.
5. **Strategy Trading** (top-level tab, no longer under Connections):
   sub-tab `OneLeg` (one EA + cTrade) or `TwoLeg` (EA A + EA B), select the
   saved executor profile(s) (`MT5 / <name>` or `MT4 / <name>`), the config
   JSON, the strategy symbol and the venue symbol each terminal quotes, then
   **START TRADING**.
6. Verify (same list as B below). The UI attaches to the child engine within
   ~500 ms; closing the UI does not stop that engine, while
   **Strategy Trading -> STOP TRADING** (hold 0.8 s) blocks new entries and
   requests a graceful stop; it never flattens.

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
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json --check-config
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json > ..\..\logs\run.log 2>&1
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
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json ^
  --symbol=XAUUSDs --mt5-profile-a="TradeQuo A" --ctrade-profile="ICM cFIX"
```

`--mt5-profile` is an alias for A; TwoLeg uses `--mt5-profile-a`
and `--mt5-profile-b`, or `--mt4-profile-a` / `--mt4-profile-b` for the MT4
store (do not mix MT5 and MT4 flags for one leg). `--check-config` prints the
selected profile lines with `password=present|missing`, never the value.
`--symbol` narrows the index-aligned `symbols` / `hftfeed_symbol_key` /
`cfix_symbol` lists to one instrument (unknown symbol or missing cFIX id =
exit 2). `--wire-a` / `--wire-b` are the broker-terminal names for that
instrument; they must be 1..11 chars of `[A-Za-z0-9._#-]` and are applied to
the leg feed remap, `AUDIT|`, `SPEC|` and the `ORDER|` symbol field (the MT4
EA rejects a chart-symbol mismatch). START from the UI always passes the
effective value (empty field = canonical); an engine-first launch without
them uses the venue `provider.<id>.symbol_map`, then the global `symbol_map`.

Relative paths resolve against the **CWD**, not the exe:

| CWD | `--config` |
|---|---|
| repo root | `config\cfix_multiasset_live.json` |
| `build` | `..\config\cfix_multiasset_live.json` |
| `build\Release` | `..\..\config\cfix_multiasset_live.json` |
| `build_release\Release` | `..\..\config\cfix_multiasset_live.json` |

Running from `build\Release` with `..\config` looks for
`build\config\cfix_multiasset_live.json`, which does not exist.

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

Example configs: `config/cfix_multiasset_live.json` (cFIX fast + TradeQuo MT5 slow),
`config/twoleg_multi_live.json` (two MT5 brokers, hedge pairs).

## 3b. Supervisor & persistence

- `tools/run_supervisor.ps1` starts the engine (and optionally the UI),
  restarts it after a crash/exit (5 s backoff, max restarts), rotates
  `logs/engine.log` by size and restarts when the heartbeat file is stale:

```powershell
powershell -ExecutionPolicy Bypass -File tools
un_supervisor.ps1 ^
  -Config config\cfix_multiasset_live.json -Engine build_release\Release\hft_mvp.exe ^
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
| Separate test account (S5 probe replica) | MqlTradeExecutor | choose, e.g. 21055 | `exec_probe_port` (off when `0`) |

- Feeder sends the CHART symbol name. TradeQuo gold is `XAUUSDs`; use the
  exact name in `"symbols"` (or map it with `"symbol_map": "FROM=TO"`).
- One feeder + one executor per terminal; a second EA on the same port is
  rejected loudly (`SECOND EA rejected`).
- The S5 external-provider probe deliberately needs a **second executor on a
  separate test account**. `exec_probe_port` must not equal any feeder,
  strategy EA, metrics or UI port; startup rejects a collision. The strategy
  EA must have `exec_guard_enabled: 0` while `exec_probe_enabled: 1` (own-trades
  and external-provider modes are exclusive). The probe sends a real
  minimum-lot Buy and closes it immediately, so never point it at the primary
  account and never run it without supervision.

## 5. Daily operation (UI)

- **Connections -> MT5 / MT4 / cTrade** - named profile manager. `+` creates
  a draft, **Save** writes it, **Delete** (confirmed) removes it. Saved names
  are listed on the right and load with one click. Password fields are DPAPI
  outside the repo; FIX 4.4 is read-only and postponed.
- **Strategy Trading -> START TRADING** - OneLeg (cTrade + one EA) or TwoLeg
  (two EA legs A/B), each executor pickable from the MT5 or MT4 store. Choose
  the strategy symbol (the config `symbols` list, or type it manually) and the
  venue symbol each terminal quotes; START is fail-closed: a symbol outside
  the config or an invalid venue symbol blocks it. The UI launches
  `hft_mvp.exe` hidden as its child; engine argv carries an absolute config
  path, `--symbol`, explicit `--wire-a`/`--wire-b` (an empty field is sent as
  canonical), and profile names, never a password. Output goes to
  `%LOCALAPPDATA%\hft-platform\engine_ui_last.log`. START locks while a child
  or fresh snapshot exists.
- **STOP TRADING** (hold 0.8 s) - the UI shutdown path. It sends an additive
  `EngineShutdown` command; the engine audits it, blocks new entries, breaks
  before the next trading step, and leaves its loop through the normal
  shutdown (venue stats, preset autosave, feed join, tick/trace/compliance
  flush). It NEVER flattens: positions and broker exits stay live,
  so flatten first if that is the intent. If the engine is still alive after
  8 s and this UI launched it, **FORCE TERMINATE (UI child)** appears (hold
  0.8 s, skips preset/venue-stat saves). An engine-first process is not killed
  by the UI. Closing the UI still only detaches.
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
| `START providers waiting: ...` | S2 fail-closed entry gate: at least one live provider has not quoted every served symbol yet. No new entries, but recovery/AUDIT/exits keep running. Check the named venue's feeder/connector and its `provider.<venue>.symbols` mapping; the line repeats every 5 s |
| `START providers ready: N live provider(s) quoted` | every live FAST/SIGNAL/SLOW provider has quoted its served symbols; entries may proceed once the other gates pass |
| `FATAL config: provider ...` / `FATAL config: providers entry ...` | S2 roster invalid (role conflict, no feed, SLOW without EA route, unknown symbol, role cap, malformed `providers`); engine exits `2` before opening sockets. Run `--check-config`, inspect `provider reg:` / `provider   :` lines, then fix the config. BACKTEST entries are metadata-only |
| `SKIP max_open_positions reached` | stack cap hit; wait for exits or FLATTEN ALL |
| `REVERT orphan pair ...` | anti-unhedged worked; check both broker journals for the closed leg |
| `REJECT ... min order spacing` | risk spacing (config `min_order_spacing_sec`, compatibility alias `min_order_time_sec` / risk_limits) |
| `SESSION [SYM] drawdown reached ... NEW entries blocked until restart` | S7 Session Control latched at the trailing points threshold. Exits/TP/SL/recovery still run; inspect the session and restart the engine only when ready to reset the synthetic balance |
| `GUARD [exec probe] entries paused (external provider slow)` | S5 probe measured open/close slower than `exec_probe_threshold_ms`; entries resume automatically on a later fast probe. Check the test account and EA latency |
| `GUARD [exec probe] entries paused (external probe offline)` | S5 has not completed a probe yet or the test EA disconnected. Entries stay fail-closed until a fast probe completes |
| `GUARD [exec probe] entries paused (external probe ambiguous - restart)` | S5 lost the link/timeout while a test open or close was unconfirmed. Inspect the separate test account manually, close any leftover minimum-lot position, then restart the engine |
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

S7 Session Control metrics: `hft_session_dd_trips_total` (latches entered),
`hft_session_dd_blocked` (`1` = new entries blocked). S5 external-provider
metrics: `hft_exec_probe_runs_total`, `hft_exec_probe_slow_total`,
`hft_exec_probe_failures_total`, `hft_exec_probe_blocked` (`1` = slow or
ambiguous), `hft_exec_probe_ready` (`1` = attached and proven, `0` = fail
closed), `hft_exec_probe_open_ms`, `hft_exec_probe_close_ms`. S2 Provider
Registry metrics: `hft_provider_total` (registered handles),
`hft_provider_quoted` (live handles that have quoted every served symbol) and
`hft_provider_ready` (`1` = Start entry gate open; BACKTEST never counts).

`--check-config` prints `session <SYM>` only when enabled, and
`exec probe : external ...` when enabled (never passwords). It also prints
`provider reg:` / `provider   :` (role, venue, name, connector, symbol map,
exec policy, served symbols) before any socket exists. A probe block or a
provider gap is not a broker error: entries stay closed until the gate clears.
Start gate acceptance on live feeds follows the market-open session; the
offline check is a replay with one provider feed withheld (no `OPEN` line).

## 9. Shutdown

1. UI: **FLATTEN ALL** if positions are open (double-confirm), or STOP the
   processors and let exits run.
2. Verify `ea audit` count 0 in both terminals.
3. If the S5 external probe is enabled, verify the separate test account is
   flat too. After an `AMBIGUOUS` probe, check that account manually before
   restarting the engine.
4. Only with the book flat: **Strategy Trading -> STOP TRADING** (hold 0.8 s)
   for a UI child, else Ctrl-C / taskkill for engine-first. STOP blocks new
   entries immediately and is a graceful shutdown, not a flatten: skipping
   step 1 leaves positions open at the broker with no engine managing them.
   If it misses the 8 s window, the UI child can be force-terminated (skips
   preset/venue-stat saves).
5. Keep `state/positions.journal` — it is empty (all closed) or will be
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
  substitute: S12 broker specs, fill modes/partial fills, S7 reconciler,
  S7 Session Control points gate, the S20 entry gate and S5 external probe are
  not modelled.
- S5 external-provider Execution Control needs a second MT5 terminal on a
  **separate test account**, a real EA attach on `exec_probe_port`, and
  `exec_guard_enabled: 0` on the strategy EA. It has only been exercised with
  deterministic fake-venue unit tests and a loopback fake-EA smoke test here;
  live EA acceptance is still pending a market-open session. The probe sends
  real orders, so do not leave it enabled
  unattended on an account that is not meant to trade.
- S7 Session Control equity points are a strategy-level guard, not broker
  equity: they use configured `point` and track closed/floating price moves
  normalized to the lots opened in the current cycle. They do not replace the
  account-level drawdown breaker or the broker statement reconciliation.
- Multi-venue execution limited to configured EA venues (2 in twoleg +
  cFIX/cTrader paths); SOR/VaR/MiFID tooling are roadmap items.