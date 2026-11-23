#include "hft/strategy.hpp"

#include <algorithm>
#include <cstring>

namespace hft {

BreakoutStrategy::BreakoutStrategy(std::uint32_t venue, const char* symbol,
                                   std::int64_t point_px,
                                   std::int64_t breakout_points,
                                   std::int64_t max_spread_points,
                                   Lots lot_micro, std::size_t window)
    : venue_(venue),
      point_px_(point_px > 0 ? point_px : 1),
      breakout_points_(breakout_points > 0 ? breakout_points : 1),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro > 0 ? lot_micro : 1),
      window_(window > 2 ? window : 2) {
    std::memset(symbol_, 0, sizeof(symbol_));
    std::strncpy(symbol_, symbol != nullptr ? symbol : "", sizeof(symbol_) - 1);
    ring_.reserve(window_);
}

void BreakoutStrategy::on_tick(const TickData& tick) {
    if (tick.venue_id != venue_) return;
    if (tick.bid <= 0 || tick.ask <= 0 || tick.ask < tick.bid) return;

    const Px spread = tick.ask - tick.bid;
    if (max_spread_points_ > 0 &&
        spread > max_spread_points_ * point_px_)
        return; // wide spread: no entry

    const Px mid = (tick.bid + tick.ask) / 2;

    // Evaluate the breakout against the PREVIOUS window range.
    if (filled_ >= std::min<std::size_t>(window_, 8)) {
        const Px hi = *std::max_element(ring_.begin(), ring_.end());
        const Px lo = *std::min_element(ring_.begin(), ring_.end());
        const Px up_need = hi + breakout_points_ * point_px_;
        const Px dn_need = lo - breakout_points_ * point_px_;
        if (mid >= up_need) {
            pending_sig_ = Signal{};
            pending_sig_.venue_id = venue_;
            pending_sig_.side = Side::Buy;
            pending_sig_.qty = lot_micro_;
            pending_sig_.reference_price = tick.ask;
            pending_sig_.confidence = 0.6;
            std::memset(pending_sig_.symbol, 0, sizeof(pending_sig_.symbol));
            std::strncpy(pending_sig_.symbol, symbol_,
                         sizeof(pending_sig_.symbol) - 1);
            pending_ = true;
            last_break_points_ =
                static_cast<double>(mid - hi) / static_cast<double>(point_px_);
            ring_.clear();
            filled_ = 0;
        } else if (mid <= dn_need) {
            pending_sig_ = Signal{};
            pending_sig_.venue_id = venue_;
            pending_sig_.side = Side::Sell;
            pending_sig_.qty = lot_micro_;
            pending_sig_.reference_price = tick.bid;
            pending_sig_.confidence = 0.6;
            std::memset(pending_sig_.symbol, 0, sizeof(pending_sig_.symbol));
            std::strncpy(pending_sig_.symbol, symbol_,
                         sizeof(pending_sig_.symbol) - 1);
            pending_ = true;
            last_break_points_ =
                static_cast<double>(lo - mid) / static_cast<double>(point_px_);
            ring_.clear();
            filled_ = 0;
        }
    }

    ring_.push_back(mid);
    if (ring_.size() > window_) ring_.erase(ring_.begin());
    filled_ = ring_.size();
}

std::optional<Signal> BreakoutStrategy::poll_signal() {
    if (!pending_) return std::nullopt;
    pending_ = false;
    return pending_sig_;
}

} // namespace hft