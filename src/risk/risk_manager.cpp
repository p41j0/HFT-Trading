#include "hft/risk.hpp"

#include <cstdio>
#include <cstdlib>

namespace hft {
namespace {

void set_rejection(std::optional<Rejection>& r, Rejection::Reason reason,
                   const char* detail) {
    Rejection rej{};
    rej.reason = reason;
    std::snprintf(rej.detail, sizeof(rej.detail), "%s", detail);
    r = rej;
}

Lots abs_lots(Lots v) noexcept { return v < 0 ? -v : v; }

} // namespace

RiskManager::RiskManager(RiskLimits limits) : limits_(limits) {}

bool RiskManager::check(const Signal& sig, Lots net_position_micro,
                        double realized_pnl, Nanos now) {
    last_rejection_.reset();

    // 1. Daily loss circuit breaker.
    if (realized_pnl < -limits_.max_daily_loss) {
        set_rejection(last_rejection_, Rejection::Reason::DailyLoss,
                      "max daily loss breached");
        ++rejected_;
        return false;
    }

    // 2. Net position limit per symbol (EXACT micro-lot arithmetic).
    const Lots signed_qty = sig.side == Side::Buy ? sig.qty : -sig.qty;
    if (abs_lots(net_position_micro + signed_qty) > limits_.max_position_micro) {
        set_rejection(last_rejection_, Rejection::Reason::PositionLimit,
                      "position limit exceeded");
        ++rejected_;
        return false;
    }

    // 3. Rolling one-hour order-rate window.
    if (now - window_start_ns_ >= 3600000000000LL) {
        window_start_ns_  = now;
        orders_in_window_ = 0;
    }
    if (orders_in_window_ >= static_cast<std::uint64_t>(limits_.max_orders_per_hour)) {
        set_rejection(last_rejection_, Rejection::Reason::OrderRate,
                      "hourly order cap reached");
        ++rejected_;
        return false;
    }

    // 4. Minimum spacing between orders (main.xml MinOrderTimeSec).
    const Nanos min_gap =
        static_cast<Nanos>(limits_.min_order_spacing_sec) * 1000000000LL;
    if (last_order_ns_ && now - *last_order_ns_ < min_gap) {
        set_rejection(last_rejection_, Rejection::Reason::MinOrderTime,
                      "min order spacing violated");
        ++rejected_;
        return false;
    }

    return true;
}

void RiskManager::record_accept(Nanos now) {
    ++orders_in_window_;
    last_order_ns_ = now;
    ++accepted_;
}

bool RiskManager::validate(const Signal& sig, Lots net_position_micro,
                           double realized_pnl, Nanos now) {
    if (!check(sig, net_position_micro, realized_pnl, now))
        return false;
    record_accept(now);
    return true;
}

} // namespace hft
