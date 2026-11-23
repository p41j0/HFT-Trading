#pragma once
// Risk analytics suite (roadmap #14): drawdown guard, volatility filter,
// slippage/TCA tracker, credit-limit check, historical VaR.
// All modules are pure/header-only so the unit suite can exercise them
// without sockets or clocks.
#include "types.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <deque>
#include <vector>

namespace hft {

// Circuit breaker on equity drawdown from the running peak.
class DrawdownGuard {
public:
    void update(double equity) {
        peak_ = std::max(peak_, equity);
        drawdown_ = peak_ - equity;
    }
    double peak() const noexcept { return peak_; }
    double drawdown() const noexcept { return drawdown_; }
    double drawdown_pct() const noexcept {
        return peak_ > 0.0 ? 100.0 * drawdown_ / peak_ : 0.0;
    }
    bool breached(double max_pct) const noexcept {
        return max_pct > 0.0 && drawdown_pct() >= max_pct;
    }

private:
    double peak_ = 0.0;
    double drawdown_ = 0.0;
};

// Realized volatility estimate over the last N mid moves, in points.
class VolatilityFilter {
public:
    explicit VolatilityFilter(std::size_t window = 64) : window_(window < 2 ? 2 : window) {}

    void on_mid(Px mid) {
        if (mid <= 0) return;
        if (last_ != 0) moves_.push_back(mid - last_);
        last_ = mid;
        while (moves_.size() > window_) moves_.pop_front();
    }

    double vol_points(Px point_px) const {
        if (moves_.size() < 2 || point_px <= 0) return 0.0;
        double sum = 0.0, sum2 = 0.0;
        for (const auto m : moves_) {
            const double v = static_cast<double>(m);
            sum += v;
            sum2 += v * v;
        }
        const double n = static_cast<double>(moves_.size());
        const double mean = sum / n;
        const double var = (sum2 / n) - mean * mean;
        return std::sqrt(var < 0.0 ? 0.0 : var) / static_cast<double>(point_px);
    }

    bool ok(Px point_px, double max_points) const {
        return max_points <= 0.0 || vol_points(point_px) <= max_points;
    }

private:
    std::size_t window_;
    std::deque<Px> moves_;
    Px last_ = 0;
};

// Pre-trade credit/notional cap: |lots| * contract * price.
class CreditLimit {
public:
    static double notional(Lots micro_lots, double contract, Px price) {
        return static_cast<double>(micro_lots) / 100.0 * contract *
               static_cast<double>(price) / 1e8;
    }
    static bool allow(double notional_value, double limit) {
        return limit <= 0.0 || notional_value <= limit;
    }
};

// Margin requirement model (leverage-based, approximation for pre-trade checks).
class MarginModel {
public:
    static double required(Lots micro_lots, double contract, Px price,
                           double leverage) {
        if (leverage <= 0.0) return 0.0;
        return CreditLimit::notional(micro_lots, contract, price) / leverage;
    }
};

// Execution-quality tracker: adverse slippage in points per fill.
class SlippageTracker {
public:
    void on_fill(Side side, Px ref_px, Px fill_px, Px point_px) {
        if (point_px <= 0) return;
        const double pts = side == Side::Buy
                               ? static_cast<double>(fill_px - ref_px) / static_cast<double>(point_px)
                               : static_cast<double>(ref_px - fill_px) / static_cast<double>(point_px);
        sum_ += pts;
        ++n_;
    }
    double avg_points() const { return n_ ? sum_ / static_cast<double>(n_) : 0.0; }
    std::uint64_t fills() const noexcept { return n_; }
    double total_points() const noexcept { return sum_; }
    void reset() { sum_ = 0; n_ = 0; }

private:
    double sum_ = 0.0;
    std::uint64_t n_ = 0;
};

// Historical VaR (99%): positive loss magnitude from a return series.
inline double historical_var99(std::vector<double> returns) {
    if (returns.empty()) return 0.0;
    std::sort(returns.begin(), returns.end());
    std::size_t idx = static_cast<std::size_t>(0.01 * static_cast<double>(returns.size()));
    if (idx >= returns.size()) idx = returns.size() - 1;
    const double q = returns[idx];
    return q < 0.0 ? -q : 0.0;
}

} // namespace hft