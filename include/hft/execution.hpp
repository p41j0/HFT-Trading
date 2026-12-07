#pragma once
// Execution layer: order model + MVP gateway stub.
// Phase-1 target: real FIX 4.4 NewOrderSingle over an accelerated TCP session
// (< 5 us round trip per the plan SLA).
#include "recovery.hpp"
#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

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

// S12: broker symbol contract spec, fetched from the EA bridge on attach.
// Volumes are exact micro-lots (0.01 lot); prices are exact Px. `fill_modes`
// is a bitmask of the fill modes the terminal reports for this symbol.
enum class FillModeBit : std::uint32_t {
    Fok    = 1u << 0,
    Ioc    = 1u << 1,
    Return = 1u << 2,
    Boc    = 1u << 3
};

struct SymbolSpec {
    char          symbol[32]      = {}; // canonical engine symbol
    std::uint32_t venue_id        = 0;  // executor venue that answered
    int           digits          = 0;
    Px            point           = 0;
    Lots          min_lots        = 0;
    Lots          max_lots        = 0;
    Lots          lot_step        = 1;
    int           stops_points    = 0;  // SYMBOL_TRADE_STOPS_LEVEL
    int           freeze_points   = 0;  // SYMBOL_TRADE_FREEZE_LEVEL
    std::uint32_t fill_modes      = 0;  // FillModeBit mask

    bool valid() const noexcept {
        return symbol[0] != '\0' && point > 0 && min_lots > 0 &&
               max_lots >= min_lots && lot_step > 0 && lot_step <= max_lots &&
               digits >= 0 && digits <= 12 && stops_points >= 0 &&
               freeze_points >= 0;
    }
    bool supports_fill(FillPolicy p) const noexcept {
        switch (p) {
            case FillPolicy::Auto:   return true;
            case FillPolicy::Fok:    return (fill_modes & (1u << 0)) != 0;
            case FillPolicy::Ioc:    return (fill_modes & (1u << 1)) != 0;
            case FillPolicy::Return: return (fill_modes & (1u << 2)) != 0;
        }
        return false;
    }
};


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
    // L1 blank-spot timing (EA-relative DELTAS in ms, appended to REPORT).
    //   ea_acc_dt_ms  = accept_time - ea_recv_time
    //   ea_deal_dt_ms = deal_time   - ea_recv_time
    // accepted->deal = ea_deal_dt_ms - ea_acc_dt_ms. Both 0 when not reported
    // (older EA, sync MT4, or reject). No engine<->terminal clock sync needed.
    std::int32_t  ea_acc_dt_ms    = -1;
    std::int32_t  ea_deal_dt_ms   = -1;
    // L1b: price the EA requested when the order was accepted (0 = absent).
    //   slip_net   = ea_acc_px   - engine send price
    //   slip_blank = avg_price   - ea_acc_px   (deal vs accepted)
    //   slip_total = avg_price   - engine send price
    Px            ea_acc_px       = 0;
};

// S8 broker bracket outcome reported by the EA. protect_position() only proves
// the command was written to the socket; this result is the venue's answer, so
// a broker rejection can be logged and never mistaken for an active bracket.
struct ProtectResult {
    std::uint64_t ticket   = 0;
    std::uint32_t venue_id = 0;
    bool          ok       = false;
    Px            sl_px    = 0;
    Px            tp_px    = 0;
    int           error    = 0;  // EA/broker error code when ok=false
};

// Market Watch symbol list answered by an EA bridge (additive LIST|SYMBOLS).
// The terminal is the only source of truth for broker suffixes ("XAUUSDecn",
// "EURUSD.p"), so the UI offers these names instead of asking the operator to
// type them. A venue that never answers leaves complete=false and the UI falls
// back to the config symbol list.
constexpr std::size_t kEaSymbolListMax = 512;
constexpr std::size_t kEaSymbolNameMax = 40;

struct EaSymbolList {
    std::vector<std::string> symbols;
    std::string              venue_note;
    std::uint32_t            venue_id = 0;
    bool                     complete = false;
    Nanos                    ts_ns    = 0;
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
    // S12: broker symbol contract specs (min/max/step, digits, point,
    // supported fill modes, stops/freeze). Requested once on attach; ignored
    // by venues that have no broker-side spec.
    virtual void request_symbol_spec(const char* symbol) { (void)symbol; }
    virtual bool take_symbol_spec(SymbolSpec& out) { (void)out; return false; }
    // Read-only lookup used by the account fan-out to size follower copies on
    // the follower's own broker grid (the primary cannot know that terminal).
    virtual bool query_symbol_spec(const char* symbol, SymbolSpec& out) const {
        (void)symbol;
        (void)out;
        return false;
    }
    // S8: broker-side protective bracket (absolute SL/TP prices). 0 leaves
    // that side without a broker level. The MT5 and MT4 EA bridges implement
    // it; other venues return false and the engine exits stay authoritative.
    virtual bool protect_position(std::uint32_t /*venue_id*/,
                                  std::uint64_t /*ticket*/,
                                  Px /*sl_px*/, Px /*tp_px*/) {
        return false;
    }
    // S8 venue answer for protect_position(). False when the venue never
    // reports outcomes (non-EA venues); the EA bridges queue them.
    virtual bool take_protect_result(ProtectResult& /*out*/) { return false; }
    // Additive: ask the terminal for its Market Watch symbol names and drain
    // the reply. Non-EA venues keep the default no-op so the UI falls back to
    // the config symbol list instead of inventing names.
    virtual void request_symbol_list() {}
    virtual bool take_symbol_list(EaSymbolList& /*out*/) { return false; }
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
