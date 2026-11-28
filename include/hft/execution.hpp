#pragma once
// Execution layer: order model + MVP gateway stub.
// Phase-1 target: real FIX 4.4 NewOrderSingle over an accelerated TCP session
// (< 5 us round trip per the plan SLA).
#include "recovery.hpp"
#include "types.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

namespace hft {

enum class OrderType : std::uint8_t {
    Market = 0, Limit, Stop, PostOnly, Iceberg, Twap, Vwap
};

// True when the venue can place it directly (Iceberg/Twap/Vwap are engine
// execution algos, not venue order types).
inline bool venue_native_order_type(OrderType t) noexcept {
    return t == OrderType::Market || t == OrderType::Limit ||
           t == OrderType::Stop || t == OrderType::PostOnly;
}
enum class TimeInForce : std::uint8_t { IOC, FOK, Day, GTC };

// S11: explicit broker fill mode. Auto lets the EA keep the symbol-supported
// mode it chose at OnInit; the others are sent to MT5 verbatim.
enum class FillPolicy : std::uint8_t { Auto = 0, Fok, Ioc, Return };

struct OrderRequest {
    std::uint64_t client_order_id = 0;
    std::uint32_t venue_id        = 0;
    char          symbol[12]      = {};
    Side          side            = Side::Buy;
    Lots          qty             = 0;   // micro-lots (EXACT)
    Px            limit_price     = 0;   // 0 for pure market orders
    OrderType     type            = OrderType::Market;
    TimeInForce   tif             = TimeInForce::FOK; // main.xml: Market FOK
    Nanos         created_ns      = 0;
    std::uint64_t position_id     = 0;  // 721= on cFIX trade: close this position
    // S11 execution policy (MT5 EA only). policy_set=false keeps the legacy
    // ORDER wire exactly as it was; the fields are additive when true.
    std::uint32_t magic           = 0;
    char          comment[32]      = {};
    FillPolicy    fill_policy      = FillPolicy::Auto;
    std::uint32_t deviation_points = 0;  // MT5 max price deviation, points
    std::uint32_t pending_ttl_ms   = 0;  // pending entry lifetime; 0 = GTC
    bool          policy_set       = false;
};

struct ExecutionReport {
    std::uint64_t client_order_id = 0;
    char          status[16]      = {}; // "FILLED" | "PARTIAL_FILL" | "REJECTED" | "NEW" | ...
    Lots          filled_qty      = 0;  // micro-lots (EXACT)
    Px            avg_price       = 0;
    Nanos         done_ns         = 0;
    Nanos         latency_ns      = 0;  // send -> report, measured locally
    bool          cumulative      = false; // filled_qty is CUMULATIVE (FIX 14=CumQty)
                                           // vs incremental (cTrader deal volume)
    std::uint64_t position_id     = 0; // FIX 721 PosMaintRptID (cFIX fill reports)
    // EA REPORT field 7 (optional): the broker's remaining position volume
    // after this deal, in micro-lots. -1 means the field was absent (older EA
    // or a non-EA venue), so the book falls back to incremental accounting.
    Lots          position_qty    = -1;
};

// Common interface for order execution venues. Implementations:
//   MarketFokGateway  — offline stub (immediate synthetic fills)
//   FixOrderSession   — FIX 4.4 NewOrderSingle (35=D) / ExecutionReport (35=8)
//   CTraderSpotSession — ProtoOANewOrderReq (2106) / ExecutionEvent (2126)
class IOrderVenue {
public:
    virtual ~IOrderVenue() = default;
    virtual std::uint64_t send_order(const OrderRequest& req) = 0;
    virtual std::optional<ExecutionReport> poll_report() = 0;

    // Optional exchange-side ground truth (EA venues): request a full
    // position-ticket snapshot, then take it once every line arrived.
    virtual void request_audit(const char* symbol) { (void)symbol; }
    virtual bool take_audit(TerminalSnapshot& out) { (void)out; return false; }
    // S8: broker-side protective bracket (absolute SL/TP prices). 0 leaves
    // that side without a broker level. Only the MT5 EA bridge implements it;
    // other venues return false and the engine exits stay authoritative.
    virtual bool protect_position(std::uint32_t /*venue_id*/,
                                  std::uint64_t /*ticket*/,
                                  Px /*sl_px*/, Px /*tp_px*/) {
        return false;
    }
    // Cancel a still-working order id (limit/stop); false when unsupported.
    virtual bool cancel_order(std::uint64_t /*id*/) { return false; }
};

// MVP stub: records orders and synthesises immediate fills so the whole
// pipeline (data -> strategy -> risk -> execution -> P&L) runs offline.
// Swap the implementation for a FIX 4.4 session once a venue is contracted.
class MarketFokGateway final : public IOrderVenue {
public:
    std::uint64_t send_order(const OrderRequest& req) override;

    std::optional<ExecutionReport> poll_report() override;
    std::uint64_t orders_sent() const noexcept { return orders_sent_; }

private:
    std::uint64_t               next_id_ = 1;
    std::uint64_t               orders_sent_ = 0;
    std::mutex                  mtx_;
    std::deque<ExecutionReport> reports_;
};

} // namespace hft
