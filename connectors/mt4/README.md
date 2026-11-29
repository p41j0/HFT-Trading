# MT4 / MQL4 EA bridge

This directory holds the MetaTrader 4 counterpart of the MT5 EA bridge:

- `MqlPriceFeeder.mq4` - streams `35=W` top-of-book lines to the engine
  `TcpSource` (slow feed, default port `20003`).
- `MqlTradeExecutor.mq4` - TCP client for `EaOrderVenue` (default port
  `21003`), with `ORDER`, `PROTECT`, `CANCEL`, `AUDIT`, `SPEC`, `AUTH`,
  `REPORT`, `POS` and `AUDITEND`.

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

## Compile verification

Compiled on 2026-11-30 with the local MetaEditor 4 compiler from both the FBS
Trader 4 and Octa Markets MetaTrader 4 installations: **0 errors, 0 warnings**
for each `.mq4`. This is a compiler result, not a terminal attach, quote or
fill test.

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
  `FILLED`; a server-side cancel is reported `CANCELLED`; a ticket that
  disappears for 30 s is reported `REJECTED`.
- Close uses `OrderClose` on the ticket. Some MT4 brokers do not support
  partial close; if the broker rejects it, the engine receives `REJECTED`, not
  a fabricated fill. If it accepts, the report contains the re-read remaining
  `OrderLots`.
- Volume must be representable at the engine's 0.01-lot scale. A symbol whose
  min/step is below 0.01 gets `SPECERR`.
- MT4 positions are netted per account/symbol. The EA does not create
  individual hedged tickets on one account; TwoLeg still means two separate
  terminals/accounts.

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

## Status

Source-level and compile-level support only. Terminal attach, quote delivery,
live fills, partial-close behavior, pending expiry and broker-side `PROTECT`
acceptance are **not** live-tested here. Test those on a demo account before
using the MT4 route for live trading.
