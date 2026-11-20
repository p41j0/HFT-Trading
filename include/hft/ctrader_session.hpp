#pragma once
// cTrader Open API (Spotware) connector — 2-leg slow leg + market orders.
//
// Wire facts (official proto: spotware/openapi-proto-messages,
// OpenApiMessages.proto + OpenApiModelMessages.proto, verified 2026-11-20):
//   - protobuf transport REQUIRES TLS on port 5035
//     (demo.ctraderapi.com / live.ctraderapi.com); port 5036 is JSON-only
//   - framing: 4-byte little-endian length prefix before each protobuf msg
//   - wrapper: ProtoMessage { int32 payloadType=1; bytes payload=2;
//                             string clientMsgId=3 }
//   - auth chain: ProtoOAApplicationAuthReq(2100){clientId=1, clientSecret=2}
//     -> ProtoOAAccountAuthReq(2102){ctidTraderAccountId=1, accessToken=2}
//     -> ProtoOASubscribeSpotsReq(2127){ctidTraderAccountId=1,
//        repeated int64 symbolId=2}
//   - quotes: ProtoOASpotEvent(2131){accountId=2, symbolId=3, bid=4, ask=5,
//     timestamp=8} — prices ABSOLUTE in 1/100000 of the quote currency
//   - orders: ProtoOANewOrderReq(2106){accountId=2, symbolId=3, orderType=4
//     (MARKET=1), tradeSide=5 (BUY=1/SELL=2), volume=6 in 1/100 unit
//     (1 lot = 10,000,000), clientOrderId=18}
//   - fills: ProtoOAExecutionEvent(2126){accountId=2, executionType=3
//     (ORDER_ACCEPTED=2, ORDER_FILLED=3, ORDER_REJECTED=7,
//     ORDER_PARTIAL_FILL=11), order=5, deal=6, errorCode=9}
//   - order errors: ProtoOAOrderErrorEvent(2132){errorCode=2, description=7}
//   - keepalive: client ProtoPingReq(51) every ~10 s; server
//     ProtoHeartbeatEvent(51) answered with ProtoPongRes(52)
//   - errors: ProtoErrorRes(50) / ProtoOAErrorRes(2142){errorCode=1}
// Secrets (clientSecret / accessToken) come from the environment — never
// from config files.
#include "execution.hpp"
#include "market_data.hpp"
#include "tls_socket.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hft {

// cTrader Open API payload types (verified against the official proto).
enum ProtoPayloadType : std::uint32_t {
    kProtoErrorRes             = 50,
    kProtoPingReq              = 51,
    kProtoPongRes              = 52,
    kProtoHeartbeatEvent       = 51, // server keepalive shares the PingReq id
    kProtoOAApplicationAuthReq = 2100,
    kProtoOAApplicationAuthRes = 2101,
    kProtoOAAccountAuthReq     = 2102,
    kProtoOAAccountAuthRes     = 2103,
    kProtoOANewOrderReq        = 2106,
    kProtoOAExecutionEvent     = 2126,
    kProtoOASubscribeSpotsReq  = 2127,
    kProtoOASubscribeSpotsRes  = 2128,
    kProtoOASpotEvent          = 2131,
    kProtoOAOrderErrorEvent    = 2132,
    kProtoOAErrorRes           = 2142,
};

// ProtoOAExecutionType (verified values).
enum ProtoExecutionType : std::int64_t {
    kExecOrderAccepted    = 2,
    kExecOrderFilled      = 3,
    kExecOrderRejected    = 7,
    kExecOrderPartialFill = 11,
};

// --- protobuf wire helpers ---------------------------------------------------
class ProtoCodec {
public:
    static void put_varint(std::string& out, std::uint64_t v);
    static bool get_varint(const char* d, std::size_t n, std::size_t& pos,
                           std::uint64_t& v);

    // field-tag bytes: (field << 3) | wire_type
    static std::string tag(std::uint32_t field, std::uint32_t wire_type);
    static void put_i64(std::string& m, std::uint32_t field, std::int64_t v);
    static void put_str(std::string& m, std::uint32_t field, const std::string& v);
    static void put_bytes(std::string& m, std::uint32_t field, const std::string& v);
    static void put_double(std::string& m, std::uint32_t field, double v); // wire type 1
};

// ProtoMessage wrapper
std::string proto_wrap(std::uint32_t payload_type, const std::string& payload,
                       const std::string& client_msg_id = "");
struct ProtoUnwrapped {
    std::uint32_t payload_type = 0;
    std::string   payload;
};
bool proto_unwrap(const char* d, std::size_t n, ProtoUnwrapped& out);

// 4-byte little-endian length prefix (Open API TCP framing)
void proto_frame(std::string& out, const std::string& msg);

// ProtoOASpotEvent payload: accountId=2, symbolId=3, bid=4, ask=5, ts=8.
// Prices are ABSOLUTE in 1/100000 of the quote currency.
struct ProtoSpot {
    std::int64_t  account_id = 0;
    std::int64_t  symbol_id  = 0;
    std::uint64_t bid        = 0; // 1/100000 of the quote currency
    std::uint64_t ask        = 0;
    std::int64_t  timestamp  = 0;
    bool          has_bid    = false;
    bool          has_ask    = false;
};
bool parse_spot_event(const char* d, std::size_t n, ProtoSpot& out);

// ProtoOANewOrderReq encoder (market order): fields 2/3/4/5/6/18.
// volume field 6 is in CENTS (1/100 unit): 1 micro-lot (0.01 lot) = 100,000
// cents — EXACT integer conversion from micro-lots.
std::string build_new_order_req(std::int64_t account_id, std::int64_t symbol_id,
                                Side side, Lots qty_micro,
                                const std::string& client_order_id);

// Parsed ProtoOAExecutionEvent payload.
struct ProtoExecution {
    std::int64_t  execution_type  = 0; // see ProtoExecutionType
    std::int64_t  order_id        = 0;
    std::uint64_t client_order_id = 0; // our numeric clientOrderId, when matched
    double        price           = 0.0;  // wire double (protobuf)
    Lots          filled_micro    = 0;    // cents/100 (EXACT: cents % 100 == 0)
    std::int64_t  position_id     = 0;
    std::string   error_code;
};
bool parse_execution_event(const char* d, std::size_t n, ProtoExecution& out);

// ProtoErrorRes / ProtoOAErrorRes payload (field 1 = errorCode string)
bool parse_error_res(const char* d, std::size_t n, std::string& error_code);

// --- session config ------------------------------------------------------------
struct CTraderConfig {
    std::string   host              = "demo.ctraderapi.com";
    std::uint16_t port              = 5035;      // protobuf = 5035 (TLS), always
    std::string   client_id;                     // openapi.ctrader.com app id
    std::int64_t  account_id        = 0;         // ctidTraderAccountId
    std::string   client_secret;                 // env CTRADER_CLIENT_SECRET
    std::string   access_token;                  // env CTRADER_ACCESS_TOKEN
    std::int64_t  symbol_id         = 1;         // legacy single symbol
    std::string   symbol_name       = "EURUSD";
    int           ping_interval_sec = 10;
    // Multi-symbol: (symbolId, TickData.symbol name); overrides the legacy
    // single symbol when non-empty. Repeated field in SubscribeSpotsReq.
    std::vector<std::pair<std::int64_t, std::string>> symbols;
};

// --- session ---------------------------------------------------------------------
// Market data (IMarketDataSource) AND market-order execution (IOrderVenue)
// on one authenticated session. poll() runs on the feed thread; order
// submission and report retrieval are thread-safe queues used by the
// trading thread.
class CTraderSpotSession final : public IMarketDataSource, public IOrderVenue {
public:
    CTraderSpotSession(CTraderConfig cfg, std::uint32_t venue_id);
    ~CTraderSpotSession() override;
    CTraderSpotSession(const CTraderSpotSession&)            = delete;
    CTraderSpotSession& operator=(const CTraderSpotSession&) = delete;

    std::size_t poll(TickBuffer& sink) override; // feed thread

    // IOrderVenue (trading thread; thread-safe)
    std::uint64_t send_order(const OrderRequest& req) override;
    std::optional<ExecutionReport> poll_report() override;

    bool          subscribed() const noexcept { return state_ == State::Subscribed; }
    std::uint64_t events_rx() const noexcept { return events_rx_; }

private:
    enum class State { Disconnected, AppAuthSent, AccAuthSent, Subscribed };

    void connect_and_start();
    void send_msg(std::uint32_t payload_type, const std::string& payload);
    void handle_payload(std::uint32_t payload_type, const std::string& payload,
                        TickBuffer& sink);
    void drain_order_queue();
    void drop_connection(Nanos retry_delay_ns);

    CTraderConfig cfg_;
    std::uint32_t venue_id_       = 0;
    std::uint32_t client_msg_seq_ = 0;
    std::uint64_t events_rx_      = 0;
    TlsSocket*    tls_            = nullptr;
    State         state_          = State::Disconnected;
    std::string   rx_;             // length-prefixed plaintext message stream
    Nanos         last_tx_ns_      = 0;
    Nanos         next_retry_ns_   = 0;

    // order path (shared between feed thread and trading thread)
    std::mutex                  order_mtx_;
    std::deque<OrderRequest>    order_queue_;
    std::deque<ExecutionReport> report_queue_;
    std::uint64_t               next_client_order_id_ = 1;
    std::unordered_map<std::int64_t, std::string> name_by_id_; // multi-symbol
    std::unordered_map<std::string, std::int64_t> id_by_name_;
};

} // namespace hft
