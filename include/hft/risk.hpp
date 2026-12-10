#pragma once
// Pre-trade risk: Phase-1 MVP checks mirroring main.xml + plan risk limits.
// Position math is exact (micro-lots); P&L accumulates in dollars.
#include "strategy.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

namespace hft {

struct SymbolRiskLimit {
    std::optional<Lots>   max_position_micro;
    std::optional<double> max_notional;
};

struct RiskLimits {
    double max_daily_loss       = 500.0; // account currency
    Lots   max_position_micro   = 10;    // |net position| per symbol (0.1 lot = 10)
    int    max_orders_per_hour  = 100;
    // Spacing between consecutive orders (main.xml MinOrderTimeSec). This is
    // NOT a position holding time; holding-time masking lives in HoldPolicy.
    int    min_order_spacing_sec = 120;
    int    max_open_positions   = 2;     // open engines per symbol (TwoLeg: 1 pair)
    double max_spread_points    = 20.0;  // main.xml: MaxSpread (also checked in strategy)
    double max_notional         = 0.0;   // per-order account-ccy cap (0 = off)
    std::unordered_map<std::string, SymbolRiskLimit> per_symbol;

    // Resolve the effective limits for one base symbol. Missing overrides
    // inherit the global values; 0 remains "off" for notional.
    RiskLimits for_symbol(const std::string& symbol) const;
    double max_notional_for(const std::string& symbol) const noexcept;
    bool valid(std::string* error) const;
};

struct Rejection {
    enum class Reason { DailyLoss, PositionLimit, OrderRate, MinOrderTime };
    Reason reason;
    char   detail[64];
};

class RiskManager {
public:
    explicit RiskManager(RiskLimits limits);

    // Returns true and records the acceptance when the order may proceed.
    // Check order: daily loss -> position -> rate -> spacing.
    bool validate(const Signal& sig, Lots net_position_micro, double realized_pnl,
                  Nanos now);

    // Pair preflight: check without consuming an acceptance slot at either
    // manager. Order-rate/spacing state only rolls forward in record_accept(),
    // so a hedge pair that fails the SECOND check leaves the first manager
    // untouched. A failed check still bumps rejected() and last_rejection().
    bool check(const Signal& sig, Lots net_position_micro, double realized_pnl,
               Nanos now);
    void record_accept(Nanos now);

    const std::optional<Rejection>& last_rejection() const noexcept { return last_rejection_; }
    std::uint64_t accepted() const noexcept { return accepted_; }
    std::uint64_t rejected() const noexcept { return rejected_; }

    // Remaining cooldown of the order-spacing gate (0 = ready now). Used by the
    // desktop UI to show "spacing 14s" without duplicating risk state.
    Nanos spacing_remaining_ns(Nanos now) const noexcept {
        if (limits_.min_order_spacing_sec <= 0 || !last_order_ns_) return 0;
        const Nanos next = *last_order_ns_ +
            static_cast<Nanos>(limits_.min_order_spacing_sec) * 1000000000LL;
        return now < next ? next - now : 0;
    }

private:
    RiskLimits               limits_;
    std::optional<Rejection> last_rejection_;

    std::uint64_t accepted_ = 0;
    std::uint64_t rejected_ = 0;

    // Rolling one-hour order-rate window.
    std::uint64_t        orders_in_window_ = 0;
    Nanos                window_start_ns_  = 0;
    std::optional<Nanos> last_order_ns_;
};

} // namespace hft
