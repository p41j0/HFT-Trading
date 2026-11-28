#pragma once
// Report-driven position state: ExecutionReports from the order venue are
// the ONLY source of truth for position/P&L. Orders are registered at send
// time (role: entry/exit) and their fills are applied as they arrive —
// no optimistic updates on the send path.
//
// ALL arithmetic is exact fixed-point:
//   volumes — micro-lots (Lots, 1e-2 lot): 0.05 - 0.02 == 0.03 EXACTLY
//   prices  — Px (1e-8)
//   realized P&L — booked from the exact integer price difference:
//     dollars = diff_px * micro_lots * (contract_size * 1e-10)
//     (EURUSD: contract 100000 -> factor 1e-5; one division at the end)
//
// Fill semantics per venue (ExecutionReport.cumulative):
//   FIX 4.4  — tag 14 (CumQty) is CUMULATIVE per ClOrdID; the keeper derives
//              incremental deltas.
//   cTrader  — each ExecutionEvent deal carries INCREMENTAL filled volume.
//   Stub     — one terminal incremental fill per order.
//
// Statuses understood: "FILLED" (terminal), "PARTIAL_FILL" (more to come),
// "REJECTED" (order dead), "NEW"/"ACCEPTED"/"INFO" (awaiting fill).
#include "execution.hpp"
#include "types.hpp"

#include <cstdint>
#include <unordered_map>

namespace hft {

// S13 PairSpec basket money exit. `pnl` is the aggregate unrealized P&L of
// both hedge legs in account currency; each limit is a positive amount and
// 0 disables it. The stop-loss wins if both are somehow true.
enum class PairMoneyExit : std::uint8_t { None, TakeProfit, StopLoss };

inline PairMoneyExit pair_money_exit(double pnl, double tp_money,
                                     double sl_money) noexcept {
    if (sl_money > 0.0 && pnl <= -sl_money) return PairMoneyExit::StopLoss;
    if (tp_money > 0.0 && pnl >= tp_money) return PairMoneyExit::TakeProfit;
    return PairMoneyExit::None;
}

class PositionKeeper {
public:
    explicit PositionKeeper(double contract_size = 100000.0,
                            Nanos pending_ttl_ns = 10000000000LL);

    // Register an in-flight order at send time (thread: trading thread).
    void register_order(std::uint64_t client_order_id, bool is_exit, Side side,
                        Lots lots, Px ref_price);

    // Apply one execution report (fill / partial / reject).
    void on_report(const ExecutionReport& rep);

    // True while an order is in flight (fills/rejects pending) — used to
    // enforce a strict one-order-at-a-time policy. Entries older than the
    // TTL are pruned so a vanished venue cannot wedge the loop.
    bool busy(Nanos now);

    Lots          net_lots()     const noexcept { return net_lots_; }
    double        realized_pnl() const noexcept { return realized_pnl_; }

    // Mark-to-market unrealized P&L at `mark` (dollars, signed).
    double unrealized_pnl(Px mark) const noexcept {
        if (net_lots_ == 0 || mark <= 0 || avg_entry_ <= 0) return 0.0;
        const Lots abs_lots = net_lots_ > 0 ? net_lots_ : -net_lots_;
        const Px diff = net_lots_ > 0 ? (mark - avg_entry_) : (avg_entry_ - mark);
        return static_cast<double>(diff * abs_lots) * (contract_ * 1e-10);
    }
    bool          open()         const noexcept { return net_lots_ != 0; }
    Side          side()         const noexcept { return side_; }
    Px            avg_entry()    const noexcept { return avg_entry_; }

    // S7 Emergency Reconciler: the broker AUDIT snapshot is ground truth.
    // Drop the local net position/pending book without touching realized P&L
    // (the closed-trade history is what the operator keeps for the session).
    void reset_position() noexcept {
        net_lots_  = 0;
        avg_entry_ = 0;
        side_      = Side::Buy;
        pending_.clear();
    }
    std::uint64_t fills()        const noexcept { return fills_; }
    std::uint64_t rejects()      const noexcept { return rejects_; }
    std::uint64_t unmatched()    const noexcept { return unmatched_; }

private:
    struct Pending {
        bool   is_exit    = false;
        Side   side       = Side::Buy;
        Lots   lots       = 0;
        Px     ref_price  = 0;
        Nanos  ts         = 0;
    };

    void apply_fill(std::uint64_t id, Side side, Lots fill_micro,
                    Px fill_price, bool is_exit, Px ref_price);
    void prune(Nanos now);

    double contract_;
    Nanos  pending_ttl_;

    Lots   net_lots_     = 0;   // signed: + long, - short (micro-lots)
    Px     avg_entry_    = 0;   // weighted entry price (Px)
    double realized_pnl_ = 0.0; // booked on reducing fills (dollars)
    Side   side_         = Side::Buy;
    std::uint64_t fills_ = 0;
    std::uint64_t rejects_ = 0;
    std::uint64_t unmatched_ = 0;

    std::unordered_map<std::uint64_t, Pending> pending_;  // in-flight orders
    std::unordered_map<std::uint64_t, Lots>    applied_;  // filled per id
};

} // namespace hft
