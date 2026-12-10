# MT5 / MQL5 EA bridge

This directory holds the MetaTrader 5 counterpart of the MT4 EA bridge:

- `MqlPriceFeeder.mq5` - streams `35=W` top-of-book lines to the engine
  `TcpSource` (slow feed, default port `20003`).
- `MqlTradeExecutor.mq5` - TCP client for `EaOrderVenue` (default port
  `21003`), with `ORDER`, `POLICY`, `PROTECT`, `CANCEL`, `AUDIT`, `SPEC`,
  `AUTH`, `REPORT`, `POS`, `AUDITEND`, `PROTECTED`, `PROTECTFAIL` and
  `LIST|SYMBOLS`.

The wire format is the one documented in
[`include/hft/ea_executor.hpp`](../../include/hft/ea_executor.hpp) and in
`docs/architecture.md` §4. MQL5 has a native socket API (`SocketCreate` /
`SocketConnect`), so unlike the MT4 build these files need no WinSock imports
and no "Allow DLL imports" switch. They still need **Algorithmic trading**
enabled because the executor places orders.

## Install

1. Copy `MqlPriceFeeder.mq5` and `MqlTradeExecutor.mq5` into
   `%APPDATA%\MetaQuotes\Terminal\<terminal-hash>\MQL5\Experts\`.
2. Compile both in MetaEditor 64 (F7). They are self-contained apart from the
   standard `<Trade\Trade.mqh>` include, so no extra include path is needed.
3. In the terminal open **Tools -> Options -> Expert Advisors**: enable
   **Allow algorithmic trading**, and add `127.0.0.1` to
   **Allow WebRequest for listed URL**. Without the whitelist the sockets fail
   with err 4014 and the bridge never connects.
4. Attach the feeder to the symbol chart with `InpPort` matching
   `slow_tcp_port` (default `20003`).
5. Attach the executor to the **same chart** with `InpPort` matching
   `ea_port` (default `21003`). `InpSymbolOverride` must be a symbol present in
   Market Watch; the chart symbol is the default.
6. Keep exactly one feeder and one executor per terminal/port. A second EA on
   the same port is rejected by the engine (`SECOND EA rejected`).

`InpHost` must be an IPv4 literal. Keep it `127.0.0.1`: the engine listener is
loopback-only.

## Protocol notes

- `ORDER` uses `OrderSendAsync` plus `OnTradeTransaction`; the EA reports
  `NEW`/`FILLED`/`PARTIAL_FILL`/`REJECTED` per deal. Close commands carry the
  position ticket (`ORDER|id|side|symbol|lots|position_ticket`), which is the
  only correct close on a hedging account.
- `REPORT` carries the broker's remaining position volume in the trailing
  field (`0.00` = flat, absent = older build).
- `PROTECT|<ticket>|<sl>|<tp>` sets an absolute SL/TP on that position
  (`0` leaves that side untouched) and answers `PROTECTED|<ticket>|<sl>|<tp>`
  or `PROTECTFAIL|<ticket>|<retcode>|<sl>|<tp>`. An unchanged repeat request is
  acknowledged instead of silently ignored, so the engine never waits for an
  outcome that cannot arrive.
- `SPEC` advertises the terminal's real digits/point, min/max/step lots,
  stops/freeze levels and fill-mode mask (`fok`, `ioc`, `return`, `boc`, or
  `-`). The engine validates order lots and the S11 fill mode against it.
- `CANCEL` deletes a resting order and answers `CANCELLED`.
- `LIST|SYMBOLS` answers `SYMBOL|<name>` for every Market Watch symbol plus
  `SYMBOLEND|<count>` (always sent, `0` = empty list; capped at 512). The
  engine publishes this list for the Strategy Trading symbol dropdown, so
  broker suffixes (`XAUUSDs`, `EURUSD.ecn`) are offered instead of guessed.
- `AUDIT` answers `POS|...` per open position plus `AUDITEND|<symbol>|<count>|<net>`;
  the engine adopts those tickets after a restart.

## Differences from the MT4 build

- MT5 exposes a native socket API; MT4 requires `ws2_32.dll` imports.
- MT5 can select FOK/IOC/RETURN/BOC per symbol; MT4 accepts only `auto`.
- MT5 fills arrive asynchronously through `OnTradeTransaction`; MT4's
  `OrderSend` is synchronous and reports the fill immediately.
- A partial close on an MT4 hedging account closes the original ticket and
  opens a new one for the remainder; the MT4 EA aliases the logical ticket.
  MT5 keeps the same position ticket, so no alias is needed.
- `SYMBOL_FILLING_RETURN` does not exist in MQL5: RETURN is implicit for
  pending orders. The EA advertises `return` only when the symbol exposes
  neither FOK nor IOC.

## Security

- No account password is read, stored or sent. MT5 login stays in the terminal.
- The optional `EA_AUTH_TOKEN` is read from `InpAuthToken` and sent as
  `AUTH|<token>`. Keep it empty only for a loopback-only test, or set the same
  value in the engine environment. Do not save a chart preset or template that
  contains a non-empty token in a shared/cloud location.
- The EA cannot log a token value; only `AUTH` connection state is printed by
  the engine.
- The engine listener and EA host must remain `127.0.0.1`. Never expose the EA
  port to a LAN or the internet.
- MQL5 sockets expose no TLS API, so the EA link is plaintext over loopback;
  TLS there would need an external terminator.
- No password, token or account value belongs in this repository or its
  configuration files.

## Demo acceptance

Both MT5 demo terminals were exercised directly over the wire (no engine),
after compiling the EAs in place:

| Terminal | Symbol | `SPEC` | near/invalid bracket | valid bracket | repeat | close |
|---|---|---|---|---|---|---|
| ICMarketsSC-Demo `53078608` (port `21004`) | `XAUUSD` | `SPEC|XAUUSD|2|0.01000000|0.01|100.00|0.01|0|0|ioc` | `PROTECTFAIL ... 10016` | `PROTECTED` | `PROTECTED` | `FILLED`, `AUDITEND 0|0.00` |
| TradeQuo-Demo `105762` (port `21003`) | `XAUUSDs` | `SPEC|XAUUSDs|...|fok` | `PROTECTFAIL ... 10016` | `PROTECTED` | `PROTECTED` | `FILLED` |

Defect found and fixed during this acceptance: `HandleProtect()` existed but
`HandleCommand()` never dispatched an incoming `PROTECT` line, so both
terminals ignored the bracket and the engine never received an outcome. The
dispatch is now present (see the comment near the `CANCEL` branch).

Not covered here: partial fills against a liquidity-limited account,
`CANCEL` of a resting limit order on MT5, and a broker-side `PROTECT`
rejection that is not a price-distance error.
