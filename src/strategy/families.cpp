#include "hft/strategy.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hft {

namespace {

Px mid_of(const TickData& t) { return (t.bid + t.ask) / 2; }

void fill_sig(Signal& s, const char* sym, Side side, Lots lots, Px ref,
              double conf) {
    s = Signal{};
    s.side = side;
    s.qty = lots;
    s.reference_price = ref;
    s.confidence = conf;
    std::strncpy(s.symbol, sym, sizeof(s.symbol) - 1);
}

} // namespace

LeadLagStrategy::LeadLagStrategy(std::uint32_t fast_venue,
                                 std::uint32_t slow_venue,
                                 const char* symbol,
                                 std::int64_t point_px,
                                 std::int64_t min_gap_points,
                                 std::int64_t max_spread_points,
                                 Lots lot_micro, int confirm_ticks)
    : fast_venue_(fast_venue),
      slow_venue_(slow_venue),
      point_px_(point_px > 0 ? point_px : 1),
      min_gap_points_(min_gap_points),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro > 0 ? lot_micro : 1),
      confirm_(confirm_ticks > 1 ? confirm_ticks : 2) {
    std::memset(symbol_, 0, sizeof(symbol_));
    std::strncpy(symbol_, symbol != nullptr ? symbol : "", sizeof(symbol_) - 1);
}

void LeadLagStrategy::on_tick(const TickData& tick) {
    if (tick.venue_id == fast_venue_) {
        fast_ = tick;
        have_fast_ = true;
        return;
    }
    if (tick.venue_id != slow_venue_) return;
    slow_ = tick;
    have_slow_ = true;
    evaluate();
}

void LeadLagStrategy::evaluate() {
    if (!have_fast_ || !have_slow_) return;
    const Px spread = slow_.ask - slow_.bid;
    if (max_spread_points_ > 0 && spread > max_spread_points_ * point_px_)
        return;

    const Px gap = mid_of(fast_) - mid_of(slow_);
    const int dir = gap > 0 ? 1 : (gap < 0 ? -1 : 0);
    last_gap_points_ = static_cast<double>(gap) / static_cast<double>(point_px_);
    if (dir != 0 && dir == run_dir_)
        ++run_;
    else {
        run_dir_ = dir;
        run_ = dir != 0 ? 1 : 0;
    }
    if (dir == 0 || run_ < confirm_) return;
    const Px abs_gap = gap > 0 ? gap : -gap;
    if (abs_gap < min_gap_points_ * point_px_) return;

    Signal s{};
    fill_sig(s, symbol_, gap > 0 ? Side::Buy : Side::Sell, lot_micro_,
             gap > 0 ? slow_.ask : slow_.bid,
             static_cast<double>(run_) / static_cast<double>(confirm_));
    s.venue_id = slow_venue_;
    pending_ = s;
    run_ = 0;
}

std::optional<Signal> LeadLagStrategy::poll_signal() {
    if (!pending_) return std::nullopt;
    auto s = pending_;
    pending_.reset();
    return s;
}

RangeFadeStrategy::RangeFadeStrategy(std::uint32_t venue, const char* symbol,
                                     std::int64_t point_px,
                                     std::int64_t band_points,
                                     std::int64_t max_spread_points,
                                     Lots lot_micro, std::size_t window)
    : venue_(venue),
      point_px_(point_px > 0 ? point_px : 1),
      band_points_(band_points > 0 ? band_points : 1),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro > 0 ? lot_micro : 1),
      window_(window > 4 ? window : 4) {
    std::memset(symbol_, 0, sizeof(symbol_));
    std::strncpy(symbol_, symbol != nullptr ? symbol : "", sizeof(symbol_) - 1);
    ring_.reserve(window_);
}

void RangeFadeStrategy::on_tick(const TickData& tick) {
    if (tick.venue_id != venue_) return;
    if (tick.bid <= 0 || tick.ask <= 0 || tick.ask < tick.bid) return;
    if (max_spread_points_ > 0 &&
        tick.ask - tick.bid > max_spread_points_ * point_px_)
        return;

    const Px mid = mid_of(tick);
    if (ring_.size() >= 8) {
        const Px hi = *std::max_element(ring_.begin(), ring_.end());
        const Px lo = *std::min_element(ring_.begin(), ring_.end());
        const Px band = band_points_ * point_px_;
        if (mid > hi + band) {
            last_fade_points_ =
                static_cast<double>(mid - hi) / static_cast<double>(point_px_);
            Signal s{};
            fill_sig(s, symbol_, Side::Sell, lot_micro_, tick.bid, 0.55);
            s.venue_id = venue_;
            pending_ = s;
            ring_.clear();
        } else if (mid + band < lo) {
            last_fade_points_ =
                static_cast<double>(lo - mid) / static_cast<double>(point_px_);
            Signal s{};
            fill_sig(s, symbol_, Side::Buy, lot_micro_, tick.ask, 0.55);
            s.venue_id = venue_;
            pending_ = s;
            ring_.clear();
        }
    }
    ring_.push_back(mid);
    if (ring_.size() > window_) ring_.erase(ring_.begin());
}

std::optional<Signal> RangeFadeStrategy::poll_signal() {
    if (!pending_) return std::nullopt;
    auto s = pending_;
    pending_.reset();
    return s;
}

MicropriceReversionStrategy::MicropriceReversionStrategy(
    std::uint32_t venue, const char* symbol, std::int64_t point_px,
    std::int64_t min_div_points, std::int64_t max_spread_points,
    Lots lot_micro)
    : venue_(venue),
      point_px_(point_px > 0 ? point_px : 1),
      min_div_points_(min_div_points > 0 ? min_div_points : 1),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro > 0 ? lot_micro : 1) {
    std::memset(symbol_, 0, sizeof(symbol_));
    std::strncpy(symbol_, symbol != nullptr ? symbol : "", sizeof(symbol_) - 1);
}

void MicropriceReversionStrategy::on_tick(const TickData& tick) {
    if (tick.venue_id != venue_) return;
    if (tick.bid <= 0 || tick.ask <= 0 || tick.ask < tick.bid) return;
    if (tick.micro_price <= 0) return; // no depth: stay silent
    if (max_spread_points_ > 0 &&
        tick.ask - tick.bid > max_spread_points_ * point_px_)
        return;

    const Px mid = mid_of(tick);
    const Px div = tick.micro_price - mid;
    last_div_points_ =
        static_cast<double>(div) / static_cast<double>(point_px_);
    const Px abs_div = div > 0 ? div : -div;
    if (abs_div < min_div_points_ * point_px_) return;

    Signal s{};
    fill_sig(s, symbol_, div > 0 ? Side::Sell : Side::Buy, lot_micro_,
             div > 0 ? tick.bid : tick.ask, 0.5);
    s.venue_id = venue_;
    pending_ = s;
}

std::optional<Signal> MicropriceReversionStrategy::poll_signal() {
    if (!pending_) return std::nullopt;
    auto s = pending_;
    pending_.reset();
    return s;
}

VwapReversionStrategy::VwapReversionStrategy(
    std::uint32_t venue, const char* symbol, std::int64_t point_px,
    std::int64_t band_points, std::int64_t max_spread_points, Lots lot_micro)
    : venue_(venue),
      point_px_(point_px > 0 ? point_px : 1),
      band_points_(band_points > 0 ? band_points : 1),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro > 0 ? lot_micro : 1) {
    std::memset(symbol_, 0, sizeof(symbol_));
    std::strncpy(symbol_, symbol != nullptr ? symbol : "", sizeof(symbol_) - 1);
}

void VwapReversionStrategy::on_tick(const TickData& tick) {
    if (tick.venue_id != venue_) return;
    if (tick.bid <= 0 || tick.ask <= 0 || tick.ask < tick.bid) return;
    if (max_spread_points_ > 0 &&
        tick.ask - tick.bid > max_spread_points_ * point_px_)
        return;

    const Px mid = mid_of(tick);
    const double w = std::max(0.5, tick.bid_size + tick.ask_size);
    pv_ += static_cast<double>(mid) * w;
    vol_ += w;
    if (vol_ <= 0.0) return;
    const Px vwap = static_cast<Px>(pv_ / vol_);
    const Px diff = mid - vwap;
    last_band_points_ =
        static_cast<double>(diff) / static_cast<double>(point_px_);
    const Px band = band_points_ * point_px_;
    if (diff > band) {
        Signal s{};
        fill_sig(s, symbol_, Side::Sell, lot_micro_, tick.bid, 0.5);
        s.venue_id = venue_;
        pending_ = s;
    } else if (diff < -band) {
        Signal s{};
        fill_sig(s, symbol_, Side::Buy, lot_micro_, tick.ask, 0.5);
        s.venue_id = venue_;
        pending_ = s;
    }
}

std::optional<Signal> VwapReversionStrategy::poll_signal() {
    if (!pending_) return std::nullopt;
    auto s = pending_;
    pending_.reset();
    return s;
}

} // namespace hft