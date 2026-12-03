# MT4 / MQL4 EA bridge

This directory holds the MetaTrader 4 counterpart of the MT5 EA bridge:

- `MqlPriceFeeder.mq4` - streams `35=W` top-of-book lines to the engine
  `TcpSource` (slow feed, default port `20003`).
- `MqlTradeExecutor.mq4` - TCP client for `EaOrderVenue` (default port
  `21003`), with `ORDER`, `PROTECT`, `CANCEL`, `AUDIT`, `SPEC`, `AUTH`,
  `REPORT`, `POS`, `AUDITEND` and `LIST|SYMBOLS`.

The wire format is the same one documented in
[`include/hft/ea_executor.hpp`](../../include/hft/ea_executor.hpp) and in the
header of `MqlTradeExecutor.mq4`.

## MQL4 transport constraint

MQL4 has no native `SocketCreate` / `SocketConnect` API. The EAs therefore
declare the Windows system-library functions directly:

```mql4
#import "ws2_32.dll"
int WSAStartup(ushort wVersionRequested, uchar &lpWSAData[]);
int socket(int af, int type, int protocol);
int connect(int s, uchar &name[], int namelen);
int send(int s, uchar &buf[], int len, int flags);
int recv(int s, uchar &buf[], int len, int flags);
...
```

This needs **Tools -> Options -> Expert Advisors -> Allow DLL imports**.
There is no third-party DLL and no HTTP/file bridge. The imported library is
the Windows Winsock system DLL only. The engine listener itself remains
loopback-only.

The tested MT4 build failed `connect` to `127.0.0.1` with
`WSAENETUNREACH (10051)` while the same port accepted 32-bit and 64-bit
PowerShell clients. Pinning the network-order loopback bytes
(`127.0.0.1` = `0x0100007F`) fixed it. Other IPv4 literals still go through
`inet_addr`.

## Compile verification

Compiled on 2026-11-30 and again on 2026-12-03 with the local MetaEditor 4
compiler from both the FBS Trader 4 and Octa Markets MetaTrader 4
installations: **0 errors, 0 warnings** for each `.mq4`.

The generated `.ex4` files are build artifacts and are ignored by git. To
compile manually:

```bat
"C:\Program Files (x86)\Octa Markets MetaTrader 4\metaeditor.exe" ^
  /compile:"C:\workspace\hft-platform\connectors\mt4\MqlPriceFeeder.mq4" ^
  /log:"C:\workspace\hft-platform\connectors\mt4\MqlPriceFeeder.log" ^
  /inc:"%APPDATA%\MetaQuotes\Terminal\<terminal-hash>\MQL4"
```

Use the same command for `MqlTradeExecutor.mq4`. The `/inc` path is optional
for these self-contained files; MetaEditor discovers the terminal include
directory when the file is under `MQL4/Experts`.

## Terminal install

1. Copy both `.mq4` files to
   `%APPDATA%\MetaQuotes\Terminal\<terminal-hash>\MQL4\Experts\` (or compile
   them in place and copy the `.ex4`).
2. In MetaEditor 4 press Compile. The files are
   self-contained; no extra include path is needed.
3. In the MT4 terminal enable **Tools -> Options -> Expert Advisors ->
   Allow DLL imports** (and algorithmic trading for the executor).
4. Attach the feeder to the feed symbol chart with `InpPort = 20003`.
5. Attach the executor to the **same symbol** chart with `InpPort = 21003`
   (or `21004` for the second venue).
6. Keep exactly one feeder and one executor per terminal/port. A second EA
   on the same port is rejected by the engine (`SECOND EA rejected`).

`InpHost` is an IPv4 literal, not a hostname. Keep it `127.0.0.1`.
`InpSymbolOverride` must be a symbol present in Market Watch; the chart symbol
is the default.

## Executor differences from the MT5 EA

- `OrderSend` is synchronous on MT4. The EA reports `FILLED` immediately, or
  `REJECTED`, instead of waiting for `OnTradeTransaction`.
- MT4 exposes no broker fill-mode selection. `SPEC` advertises `-`; only a
  POLICY fill of `auto` is accepted. Explicit `fok`, `ioc` or `return` is
  rejected fail-closed instead of being silently ignored.
- Pending orders are reported as `NEW` and then polled. A fill is reported
  `FILLED`; a server-side cancel is reported `CANCELLED`; an expired ticket
  (checked via `OrderExpiration()`) is deleted and reported `CANCELLED`; a
  ticket that disappears for 30 s is reported `REJECTED`.
- Close uses `OrderClose` on the ticket. Some MT4 brokers do not support
  partial close; if the broker rejects it, the engine receives `REJECTED`, not
  a fabricated fill. If it accepts, the report contains the re-read remaining
  `OrderLots`. When `OrderClose` returns true but the ticket still shows the old
  volume (server update lag), the EA trusts the successful close and reports the
  requested volume instead of a false `REJECTED`. A ticket that no longer exists
  is reported `REJECTED` with `position_lots = -0.02` (parsed as -2
  micro-lots); the engine drops it from `open_pos` instead of resending close
  for a netted-off ticket. On a hedging account a partial close closes the
  original ticket and opens a **new ticket** for the remainder; the EA
  snapshots open tickets before the close and aliases the logical ticket to the
  new remainder, so the engine's next close-by-ticket still targets the live
  position. The alias is in-memory only; after an EA/terminal restart `AUDIT`
  reports the broker remainder ticket, recovery adopts that ticket, and the
  stale logical ticket answers the `-0.02` sentinel. Both paths were verified
  on the demo account.
- `PROTECT` outcomes are reported: `PROTECTED|<ticket>|<sl>|<tp>` when the
  bracket is live and `PROTECTFAIL|<ticket>|<err>|<sl>|<tp>` when the EA or
  broker rejects it. `protect_position()` returning true only means the frame
  was written, so the engine logs the rejection and keeps its internal TP/SL
  authoritative instead of treating a rejected bracket as active.
- Volume must be representable at the engine's 0.01-lot scale. A symbol whose
  min/step is below 0.01 gets `SPECERR`.
- MT4 account type is broker-defined. A netting account has one ticket per
  symbol; a hedging account can return several tickets for the same symbol
  (the acceptance terminal did). The engine book tracks net lots; TwoLeg still
  means two separate terminals/accounts.
- The executor switches its socket to non-blocking after `connect` and calls
  `recv` every timer tick. A graceful engine shutdown is seen as `recv == 0`
  and triggers reconnect. Before this fix `FIONREAD == 0` also covered EOF, so
  the EA stayed attached to a dead socket until the chart was reloaded.
- `LIST|SYMBOLS` answers `SYMBOL|<name>` for every Market Watch symbol plus
  `SYMBOLEND|<count>` (always sent, `0` = empty list; capped at 512). The
  engine publishes this list for the Strategy Trading symbol dropdown, so
  broker suffixes (`XAUUSDs`, `EURUSD.ecn`) are offered instead of guessed.

## Security

- No account password is read, stored or sent. MT4 login stays in the terminal.
- The optional `EA_AUTH_TOKEN` is read from the executor's `InpAuthToken` input field
  and sent as `AUTH|<token>`. Keep it empty only for a loopback-only test, or
  set the same value in the engine environment. Do not save a chart preset or
  template that contains a non-empty token in a shared/cloud location.
- The EA cannot log a token value; only `AUTH` connection state is printed by
  the engine.
- The engine listener and EA host must remain `127.0.0.1`. Never expose the EA
  port to a LAN or the internet.
- No password, token or account value belongs in this repository or its
  configuration files.

## Demo acceptance (2026-12-03)

Tested on the Exness-Trial9 demo terminal (login `70711965`), XAUUSD chart,
OneLeg with the cFIX demo feed, canonical `XAUUSDs`, wire `XAUUSD`, profile
`MT4-B` (`20005/21005`).

Passed:

- Feeder reached `127.0.0.1:20005` and executor reached `127.0.0.1:21005`;
  the engine logged `EA client connected` and `SPEC` (`digits=3`,
  `point=0.001`, lots `0.01..200.00`, step `0.01`, fill modes `-`).
- One market fill: `OPEN 0.01 ref=3641.883` -> `EXEC FILLED 0.01 @3641.883`,
  ticket `1077331138`; the MT4 journal logged the open.
- `PROTECT t=1077331138 sl=4641.883 tp=2641.883`; the MT4 journal logged
  `modify ... sl:4641.883 tp:2641.883 ok`.
- STOP with three open BUY `0.01` tickets (`0.03` net): `STOP requested`,
  `entries blocked`, engine exit 0, no `ORDER`/`CLOSE` after the STOP line,
  and the tickets remained open at the broker.
- A restart with the same state adopted all three tickets:
  `RECOVERY adopt ... adopt=3 unknown=0 stale=0`.

Follow-up protocol test on the same demo account (raw wire, no engine):

- Partial close is real: open `0.02` -> close `0.01` returned
  `REPORT|FILLED|0.01|...|0.01`; the terminal journal logged
  `order ... closed at price ...` and
  `remainder of order ... was opened : <new ticket>`. Closing the remainder by
  the **logical** ticket then succeeded (`FILLED`, `left=0.00`) thanks to the
  executor alias; `AUDIT` reported the logical ticket for the live position.
- Pending LIMIT with TTL `0` (GTC) returned `NEW` and `CANCEL` returned
  `CANCELLED`. TTL 60 s and 600 s were rejected by the server (`err=3`,
  invalid expiration); TTL 660 s (11 min) was accepted.
- Server-side expiry is visible in the terminal journal
  (`pending order #... expired`) but MT4 keeps the ticket listed in
  `MODE_TRADES`, so a plain `recv`-driven poll never saw a state change. The
  executor now also checks `OrderExpiration()` on every tracked pending order,
  deletes the expired ticket and reports `CANCELLED` (delete retry throttled
  to 1 s). Verified twice on the demo account: one order expired at 13:49:58
  and a fresh one at 13:52:59, both times the terminal journal logged
  `delete pending order` / `expired` / `was deleted` and the live session
  received `REPORT|<id>|CANCELLED`, which the engine maps to a dead order. If
  the terminal removes the ticket before the sweep sees it, the 30 s watchdog
  still reports `REJECTED`.
- A `CANCEL` for a pending order also failed after the EA had lost its
  tracking slot (terminal restart between place and cancel); the EA log has no
  `CANCEL` output and the order stayed at the broker until manual cleanup.
- `PROTECT` outcomes (2026-12-03): a far bracket returned
  `PROTECTED|<ticket>|3616.93100000|3716.93100000`; an impossible SL above the
  market for a BUY returned `PROTECTFAIL|<ticket>|130|...`; an unknown ticket
  returned `PROTECTFAIL|<ticket>|4108|0|0`. On the engine side, a fake EA
  answering `PROTECTFAIL|...|130` produced
  `PROTECT [EURUSD/A] t=... FAILED err=130 - broker rejected; engine TP/SL
  stays authoritative`, so a rejected bracket is never treated as live.
- Alias after restart (2026-12-03): partial close left broker ticket
  `1077657126` behind logical `1077657125`; after an EA restart `AUDIT`
  reported `POS|1077657126|...`, a close of the stale logical ticket returned
  `REJECTED ...|-0.02`, and closing `1077657126` returned
  `FILLED|0.01|...|0.00`. Recovery therefore adopts the broker ticket. The
  "`CANCEL` after lost tracking slot" item below is unrelated to closes.

Observed limits and residual:

- The terminal was a hedging account: three separate BUY tickets were open at
  STOP. `max_open_positions` is an engine/symbol guard, not a per-ticket cap;
  do not treat it as a hard ticket limit on hedging accounts. It counts open
  positions per engine/symbol in the engine book, so one logical position can
  still be several broker tickets (stacked entries, partial-close remainders)
  and the terminal can hold more tickets than the configured number. Size the
  risk limits against net exposure, not ticket count.
- A reversal opened a BUY that netted the SELL to zero. The engine then sent
  CLOSE for both old tickets; the EA reported `err=4108` (unknown ticket), so
  the engine paused entries on the book/broker mismatch. The EA now maps a
  failed `OrderClose` with `4108` or an unselectable ticket to
  `position_lots = -0.02`, and the engine drops that ticket with
  `CLOSE GONE` instead of retrying. Re-tested on the demo account: a repeat
  close of an already-closed ticket returned
  `REPORT|REJECTED|0.00|...|-0.02` on both `MT4-A` and `MT4-B`.
- A broker-side `PROTECT` rejection was not exercised.
- The saved `MT4-B` profile originally recorded `ICMarketsSC-Demo04` while the
  accepted terminal was `Exness-Trial9`; it now records `Exness-Trial9`, matching
  `MT4-A`. The EA bridge does not read the password or check the server, so keep
  login/server accurate in both profiles or TwoLeg duplicate-account detection
  becomes meaningless.

A separate cleanup engine started with a different working directory saw the
three broker tickets as unknown and emergency-closed them; the account then
reported `0 tickets`. That is cleanup, not part of the acceptance proof.
