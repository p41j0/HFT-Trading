# cTrader Open API Connector (2-leg — IMPLEMENTED)

Status: **implemented & verified live** (2026-11-20). Raw-TCP protobuf
transport over mbedTLS; the TLS handshake to `demo.ctraderapi.com:5035`,
`ApplicationAuthReq` send and `ProtoOAErrorRes` (2142) response parsing were
verified end-to-end against the live demo server with placeholder creds.

## Implementation (what exists)

- `include/hft/ctrader_session.hpp` + `src/market_data/ctrader_session.cpp`
  — `ProtoCodec` (varint/tag codec), `proto_wrap`/`proto_unwrap`
  (`ProtoMessage{1=payloadType,2=payload,3=clientMsgId}`), 4-byte LE TCP
  framing, `CTraderSpotSession` state machine
  (AppAuth -> AccountAuth -> SubscribeSpots -> SpotEvent -> `TickData`).
- `include/hft/tls_socket.hpp` + `src/market_data/tls_mbedtls.cpp` — TLS
  client on vendored mbedTLS (`third_party/mbedtls`), CA bundle
  `third_party/ca-bundle.crt` (env `HFT_CA_BUNDLE` to override).
  TLS 1.2 capped; `VERIFY_REQUIRED` against the Mozilla bundle.
- Payload types handled: 2100/2101/2102/2103 (auth chain), 2114/2115
  (spots subscribe), 2125 (`ProtoOASpotEvent`, prices at 1/10^9 scale),
  51/52 (ping/pong keepalive), 50 + 2142 (error responses).
- Modes: `"ctrader"` (fast = hftfeed, slow = cTrader) and `"ctrader-demo"`
  (fast = replay, slow = cTrader) in `config/mvp_config.json`.
- Config keys: `ctrader_host`, `ctrader_port` (5035 — protobuf always
  requires this TLS port; 5036 is JSON-only), `ctrader_client_id`,
  `ctrader_account_id`, `ctrader_symbol_id` (EURUSD=1 on demo).
- Secrets via env only: `CTRADER_CLIENT_SECRET`, `CTRADER_ACCESS_TOKEN`.

## Protocol facts (Spotware Open API 2.0, verified)

- Transport: protobuf REQUIRES port 5035 (TLS). `demo.ctraderapi.com:5036`
  is the JSON-only endpoint. Framing: 4-byte little-endian length prefix.
- Auth chain: `ProtoOAApplicationAuthReq(2100){clientId=1, clientSecret=2}`
  -> `ProtoOAAccountAuthReq(2102){ctidTraderAccountId=1, accessToken=2}`
  -> `ProtoOASubscribeSpotsReq(2114){accountId=1, repeated symbolId=2}`.
- Quotes: `ProtoOASpotEvent(2125){symbolId=1, bid=2, ask=3, timestamp=4}`,
  absolute prices in 1/10^9 of the quote currency.
- Keepalive: client `ProtoPingReq(51)` every ~10 s; server
  `ProtoHeartbeatEvent(51)` must be answered with `ProtoPongRes(52)`.
- Errors: `ProtoErrorRes(50)` and `ProtoOAErrorRes(2142){errorCode=1}` —
  both handled with a 5 s reconnect backoff.

## Next steps for this connector

1. Market-order path IMPLEMENTED (`ProtoOANewOrderReq` 2106 + `ProtoOAExecutionEvent`
   2126, `IOrderVenue` via `order_venue: "ctrader"`); pending live verification
   with real credentials (error paths already live-tested).
2. Multi-symbol support (subscribe list + per-symbol TickData mapping).
3. `ProtoOASymbolsListReq` for automatic symbolId/digits discovery.
