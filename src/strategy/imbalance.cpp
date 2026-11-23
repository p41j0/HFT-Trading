#include "hft/strategy.hpp"

#include <cmath>
#include <cstring>

namespace hft {

ImbalanceScalperStrategy::ImbalanceScalperStrategy(std::uint32_t venue,
                                                   const char* symbol,
                                                   std::int64_t point_px,
                                                   double threshold,
                                                   std::int64_t max_spread_points,
                                                   Lots lot_micro)
    : venue_(venue),
      point_px_(point_px > 0 ? point_px : 1),
      threshold_(threshold > 0.0 ? threshold : 0.5),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro > 0 ? lot_micro : 1) {
    std::memset(symbol_, 0, sizeof(symbol_));
    std::strncpy(symbol_, symbol != nullptr ? symbol : "", sizeof(symbol_) - 1);
}

void ImbalanceScalperStrategy::on_tick(const TickData& tick) {
    if (tick.venue_id != venue_) return;
    if (tick.bid <= 0 || tick.ask <= 0 || tick.ask < tick.bid) return;

    const Px spread = tick.ask - tick.bid;
    if (max_spread_points_ > 0 && spread > max_spread_points_ * point_px_) return;

    double imb = static_cast<double>(tick.imbalance);
    if (imb == 0.0 && tick.bid_size > 0.0 && tick.ask_size > 0.0) {
        const double b = tick.bid_size;
        const double a = tick.ask_size;
        imb = (b - a) / (b + a);
    }
    last_imb_ = imb;
    if (std::fabs(imb) < threshold_) return;

    Signal s{};
    s.venue_id = venue_;
    s.side = imb > 0.0 ? Side::Buy : Side::Sell;
    s.qty = lot_micro_;
    s.reference_price = s.side == Side::Buy ? tick.ask : tick.bid;
    s.confidence = std::fabs(imb);
    std::strncpy(s.symbol, symbol_, sizeof(s.symbol) - 1);
    pending_ = s;
}

std::optional<Signal> ImbalanceScalperStrategy::poll_signal() {
    if (!pending_) return std::nullopt;
    auto s = pending_;
    pending_.reset();
    return s;
}

} // namespace hft