#include "hft/strategy.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace hft {

MomentumArbitrageStrategy::MomentumArbitrageStrategy(std::uint32_t fast_venue,
                                                     std::uint32_t slow_venue,
                                                     const char*   symbol,
                                                     std::int64_t  point_px,
                                                     std::int64_t  min_gap_points,
                                                     std::int64_t  max_spread_points,
                                                     Lots          lot_micro,
                                                     int           signal_mode,
                                                     double        commission_points)
    : fast_venue_(fast_venue),
      slow_venue_(slow_venue),
      fast_venues_{fast_venue},
      point_px_(point_px),
      min_gap_points_(min_gap_points),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro),
      signal_mode_(signal_mode == 0 ? 0 : 1),
      commission_points_(commission_points > 0.0 ? commission_points : 0.0) {
    std::strncpy(symbol_, symbol, sizeof(symbol_) - 1);
    symbol_[sizeof(symbol_) - 1] = '\0';
}

void MomentumArbitrageStrategy::set_fast_venues(
    std::vector<std::uint32_t> venues) {
    fast_venues_.clear();
    fast_venues_.push_back(fast_venue_);
    for (const auto v : venues) {
        if (v == 0 || v == slow_venue_ || v == fast_venue_) continue;
        if (std::find(fast_venues_.begin(), fast_venues_.end(), v) ==
            fast_venues_.end())
            fast_venues_.push_back(v);
    }
}

void MomentumArbitrageStrategy::set_signal_venues(
    std::vector<std::uint32_t> venues) {
    signal_venues_.clear();
    for (const auto v : venues) {
        if (v == 0 || v == slow_venue_) continue;
        if (std::find(fast_venues_.begin(), fast_venues_.end(), v) !=
            fast_venues_.end())
            continue;
        if (std::find(signal_venues_.begin(), signal_venues_.end(), v) ==
            signal_venues_.end())
            signal_venues_.push_back(v);
    }
}

void MomentumArbitrageStrategy::on_tick(const TickData& tick) {
    if (!symbol_eq(tick.symbol, symbol_)) return;
    ++ticks_seen_;
    const bool fast_tick =
        std::find(fast_venues_.begin(), fast_venues_.end(),
                  tick.venue_id) != fast_venues_.end() ||
        std::find(signal_venues_.begin(), signal_venues_.end(),
                  tick.venue_id) != signal_venues_.end();
    if (fast_tick) {
        fast_ = tick;
        have_fast_ = true;
        evaluate();
    } else if (tick.venue_id == slow_venue_) {
        slow_ = tick;
        have_slow_ = true;
        evaluate(); // slow ticks must also re-evaluate: the fast (replay)
                    // leg can exhaust before the slow venue connects live
    }
}

void MomentumArbitrageStrategy::evaluate() {
    if (!have_fast_ || !have_slow_ || pending_) return;

    // EXACT integer mid-points: (bid + ask) / 2 in Px units - halved via one
    // bit shift; 1e-8 scale keeps the LSB for odd sums.
    const Px fast_mid = use_microprice_ && fast_.micro_price > 0
                            ? fast_.micro_price
                            : (fast_.bid + fast_.ask) / 2;
    const Px slow_mid = use_microprice_ && slow_.micro_price > 0
                            ? slow_.micro_price
                            : (slow_.bid + slow_.ask) / 2;
    const Px mid_gap_px = fast_mid - slow_mid;
    last_gap_points_ =
        static_cast<double>(mid_gap_px) / static_cast<double>(point_px_);

    // Liquidity filter: skip when the slow venue is already too wide
    // (main.xml MaxSpread) - execution there would eat the whole gap.
    const std::int64_t slow_spread_points =
        (slow_.ask - slow_.bid) / point_px_;
    if (slow_spread_points > max_spread_points_) return;

    // Cost model: MinLevel + current slow spread + commission. With
    // signal_mode 1 the gap itself is measured at the prices actually
    // tradable (fast bid vs slow ask for a Buy, fast ask vs slow bid for a
    // Sell), so a signal only fires when the edge covers execution cost.
    std::int64_t threshold_px = 0;
    std::int64_t buy_gap_px  = mid_gap_px;
    std::int64_t sell_gap_px = mid_gap_px;
    if (signal_mode_ == 1) {
        buy_gap_px  = fast_.bid - slow_.ask;
        sell_gap_px = fast_.ask - slow_.bid;
    } else {
        buy_gap_px  = mid_gap_px;
        sell_gap_px = mid_gap_px;
    }
    last_buy_gap_points_ =
        static_cast<double>(buy_gap_px) / static_cast<double>(point_px_);
    last_sell_gap_points_ =
        static_cast<double>(sell_gap_px) / static_cast<double>(point_px_);
    threshold_px =
        (min_gap_points_ + slow_spread_points) * point_px_ +
        std::llround(commission_points_ * static_cast<double>(point_px_));
    if (threshold_px < point_px_) threshold_px = point_px_; // never free
    last_threshold_points_ =
        static_cast<double>(threshold_px) / static_cast<double>(point_px_);

    Signal sig{};
    std::strncpy(sig.symbol, symbol_, sizeof(sig.symbol) - 1);
    sig.qty      = lot_micro_;
    sig.venue_id = slow_venue_;

    const auto conf_for = [&](std::int64_t edge_px) {
        const double n = static_cast<double>(edge_px) /
                         static_cast<double>(2 * threshold_px);
        return n < 0.0 ? 0.0 : (n > 1.0 ? 1.0 : n);
    };

    if (buy_gap_px >= threshold_px) {
        sig.side            = Side::Buy;  // fast leading up: slow should catch up
        sig.reference_price = slow_.ask;
        sig.confidence      = conf_for(buy_gap_px);
        sig.edge_points     = static_cast<double>(buy_gap_px) /
                              static_cast<double>(point_px_);
        pending_ = sig;
    } else if (sell_gap_px <= -threshold_px) {
        sig.side            = Side::Sell; // fast leading down
        sig.reference_price = slow_.bid;
        sig.confidence      = conf_for(-sell_gap_px);
        sig.edge_points     = static_cast<double>(-sell_gap_px) /
                              static_cast<double>(point_px_);
        pending_ = sig;
    }
    // NOTE: no side effect beyond pending_ - poll_signal() is consumed per tick.
}

std::optional<Signal> MomentumArbitrageStrategy::poll_signal() {
    return std::exchange(pending_, std::nullopt);
}

// --- MeanReversionStrategy -----------------------------------------------------

MeanReversionStrategy::MeanReversionStrategy(std::uint32_t venue, const char* symbol,
                                             std::int64_t point_px,
                                             std::int64_t entry_dev_points,
                                             Lots lot_micro, std::size_t window)
    : venue_(venue),
      point_px_(point_px),
      entry_dev_points_(entry_dev_points),
      lot_micro_(lot_micro),
      window_(window) {
    std::strncpy(symbol_, symbol, sizeof(symbol_) - 1);
    symbol_[sizeof(symbol_) - 1] = '\0';
    ring_.assign(window_ ? window_ : 1, 0);
}

void MeanReversionStrategy::on_tick(const TickData& tick) {
    if (!symbol_eq(tick.symbol, symbol_)) return;
    if (tick.venue_id != venue_) return;
    ++ticks_seen_;

    const Px mid = (tick.bid + tick.ask) / 2;
    // rolling window update (O(1): evict oldest, add newest)
    if (filled_ >= ring_.size()) {
        sum_ -= ring_[head_];
        ring_[head_] = mid;
        sum_ += mid;
        head_ = (head_ + 1) % ring_.size();
        filled_ = ring_.size();
    } else {
        ring_[head_] = mid;
        head_ = (head_ + 1) % ring_.size();
        sum_ += mid;
        ++filled_;
    }
    evaluate();
}

void MeanReversionStrategy::evaluate() {
    if (filled_ < ring_.size() || pending_) return;

    const Px mid  = (ring_[(head_ + ring_.size() - 1) % ring_.size()]);
    const Px mean = sum_ / static_cast<std::int64_t>(filled_); // exact integer mean
    const Px dev  = mid - mean;
    last_dev_points_ = static_cast<double>(dev) / static_cast<double>(point_px_);

    Signal sig{};
    std::strncpy(sig.symbol, symbol_, sizeof(sig.symbol) - 1);
    sig.qty      = lot_micro_;
    sig.venue_id = venue_;

    if (dev <= -entry_dev_points_ * point_px_) {
        sig.side            = Side::Buy;  // below the mean: revert up expected
        sig.reference_price = 0;          // caller fills at venue best quote
        sig.confidence      = std::min(
            1.0, static_cast<double>(-dev) /
                     static_cast<double>(2 * entry_dev_points_ * point_px_));
        sig.edge_points     = static_cast<double>(-dev) /
                              static_cast<double>(point_px_);
        pending_ = sig;
    } else if (dev >= entry_dev_points_ * point_px_) {
        sig.side            = Side::Sell; // above the mean: revert down expected
        sig.reference_price = 0;
        sig.confidence      = std::min(
            1.0, static_cast<double>(dev) /
                     static_cast<double>(2 * entry_dev_points_ * point_px_));
        sig.edge_points     = static_cast<double>(dev) /
                              static_cast<double>(point_px_);
        pending_ = sig;
    }
}

std::optional<Signal> MeanReversionStrategy::poll_signal() {
    return std::exchange(pending_, std::nullopt);
}

} // namespace hft
