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
    const Nanos now =
        tick.receive_ts_ns != 0 ? tick.receive_ts_ns : now_ns();
    const bool fast_tick =
        std::find(fast_venues_.begin(), fast_venues_.end(),
                  tick.venue_id) != fast_venues_.end() ||
        std::find(signal_venues_.begin(), signal_venues_.end(),
                  tick.venue_id) != signal_venues_.end();
    bool updated = false;
    if (fast_tick) {
        if (gap_.accept_fast(tick, now, point_px_)) {
            fast_ = tick;
            have_fast_ = true;
            updated = true;
            // Momentum: record the fast mid for impulse/reversal measurement.
            if (momentum_window_ms_ > 0) {
                const Px fm = (fast_.bid + fast_.ask) / 2;
                fast_hist_.push_back({now, fm});
                const Nanos cutoff =
                    now - static_cast<Nanos>(momentum_window_ms_) * 1000000LL;
                while (!fast_hist_.empty() && fast_hist_.front().ts < cutoff)
                    fast_hist_.erase(fast_hist_.begin());
                if (fast_hist_.size() > 4096) fast_hist_.erase(fast_hist_.begin());
            }
        }
    } else if (tick.venue_id == slow_venue_) {
        if (gap_.accept_slow(tick, now, point_px_)) {
            slow_ = tick;
            have_slow_ = true;
            updated = true;
        }
    } else {
        return;
    }
    if (updated) {
        if (have_fast_ && have_slow_)
            gap_.sample_shift(fast_, slow_, now);
        evaluate(now);
    }
}

void MomentumArbitrageStrategy::evaluate(Nanos now) {
    if (!have_fast_ || !have_slow_ || pending_) return;

    // EXACT integer mid-points: (bid + ask) / 2 in Px units - halved via one
    // bit shift; 1e-8 scale keeps the LSB for odd sums. Raw (unshifted) mid
    // stays the dashboard metric; the tradable gaps come from GapEngine.
    const Px fast_mid = use_microprice_ && fast_.micro_price > 0
                            ? fast_.micro_price
                            : (fast_.bid + fast_.ask) / 2;
    const Px slow_mid = use_microprice_ && slow_.micro_price > 0
                            ? slow_.micro_price
                            : (slow_.bid + slow_.ask) / 2;
    const Px mid_gap_px = fast_mid - slow_mid;
    last_gap_points_ =
        static_cast<double>(mid_gap_px) / static_cast<double>(point_px_);

    // Cost model: MinLevel + current slow spread + commission, then the S4
    // feed filters apply (AutoShift, AvgSpread, FastCoef, MinGapFast, TPS,
    // GapConfirmation, SlowJump, bad-data and freeze).
    const GapEval g =
        gap_.evaluate(fast_, slow_, point_px_, min_gap_points_,
                      commission_points_, signal_mode_, use_microprice_,
                      now);
    last_buy_gap_points_ = g.buy_gap_points;
    last_sell_gap_points_ = g.sell_gap_points;
    last_threshold_points_ = g.threshold_points;

    // Liquidity filter: skip when the slow venue is already too wide
    // (main.xml MaxSpread) - execution there would eat the whole gap.
    const std::int64_t slow_spread_points =
        (slow_.ask - slow_.bid) / point_px_;
    if (slow_spread_points > max_spread_points_) return;

    if (!g.buy_ok && !g.sell_ok) return;

    // Momentum entry gate (when enabled): the gap must be opening BECAUSE the
    // fast venue is moving, not merely a static level. Buy requires fast moving
    // up >= entry_points over the window; sell requires fast moving down.
    if (momentum_entry_points_ > 0.0) {
        const double mo = fast_momentum_points();
        const bool buy_ok  = g.buy_ok && mo >= momentum_entry_points_;
        const bool sell_ok = g.sell_ok && mo <= -momentum_entry_points_;
        if (!buy_ok && !sell_ok) return;
    }

    Signal sig{};
    std::strncpy(sig.symbol, symbol_, sizeof(sig.symbol) - 1);
    sig.qty      = lot_micro_;
    sig.venue_id = slow_venue_;

    const auto conf_for = [&](std::int64_t edge_px) {
        const double n = static_cast<double>(edge_px) /
                         static_cast<double>(2 * g.threshold_px);
        return n < 0.0 ? 0.0 : (n > 1.0 ? 1.0 : n);
    };

    // Position-aware gate: an opposite-side signal against an open position
    // would silently reverse the book. Suppress it (the engine's tpsl exit
    // closes the position on its own target); same-direction signals still
    // stack up to max_open_positions.
    if (position_aware_ && pos_side_.has_value()) {
        const bool opposite =
            (pos_side_ == Side::Buy && g.sell_ok && !g.buy_ok) ||
            (pos_side_ == Side::Sell && g.buy_ok && !g.sell_ok);
        if (opposite) {
            pos_exit_hint_ = true; // keeper exit path owns the close
            return;
        }
    }
    if (g.buy_ok) {
        sig.side            = Side::Buy;  // fast leading up: slow should catch up
        sig.reference_price = slow_.ask;
        sig.signal_px       = slow_.ask;  // A3 anchor
        sig.confidence      = conf_for(g.buy_gap_px);
        sig.edge_points     = g.buy_gap_points;
        pending_ = sig;
    } else {
        sig.side            = Side::Sell; // fast leading down
        sig.reference_price = slow_.bid;
        sig.signal_px       = slow_.bid;  // A3 anchor
        sig.confidence      = conf_for(-g.sell_gap_px);
        sig.edge_points     = -g.sell_gap_points;
        pending_ = sig;
    }
    // NOTE: no side effect beyond pending_ - poll_signal() is consumed per tick.
}

std::optional<Signal> MomentumArbitrageStrategy::poll_signal() {
    return std::exchange(pending_, std::nullopt);
}

void MomentumArbitrageStrategy::on_position(Lots net_lots_micro) noexcept {
    net_lots_ = net_lots_micro;
    pos_side_ = net_lots_ > 0 ? std::optional<Side>(Side::Buy)
              : net_lots_ < 0 ? std::optional<Side>(Side::Sell)
                              : std::nullopt;
    if (net_lots_ == 0) {
        pos_entry_px_  = 0;
        pos_exit_hint_ = false;
        have_entry_gap_ = false;
        entry_gap_signed_ = 0.0;
    } else if (!have_entry_gap_ && have_fast_ && have_slow_) {
        // Flat -> open transition: latch the entry fast-vs-slow gap, signed so
        // positive means "aligned with the position's mean-reversion hope"
        // (fast above slow for a Buy: slow is expected to rise toward fast).
        const double g = last_gap_points_; // fast_mid - slow_mid, points
        entry_gap_signed_ = (pos_side_ == Side::Buy) ? g : -g;
        have_entry_gap_ = true;
    }
}

double MomentumArbitrageStrategy::live_gap_convergence_points() const noexcept {
    if (!pos_side_.has_value() || !have_entry_gap_) return 0.0;
    // Current signed gap in the position's favour (same sign convention as the
    // latched entry gap): how much the slow venue has caught up to fast.
    const double g = last_gap_points_;
    const double cur = (pos_side_ == Side::Buy) ? g : -g;
    // Convergence = entry gap shrinks toward 0: entry_signed - current_signed
    // grows as the live gap contracts. Positive => slow is catching up.
    return entry_gap_signed_ - cur;
}

bool MomentumArbitrageStrategy::gap_converged(double converge_points,
                                              double widen_points) const noexcept {
    if (!pos_side_.has_value() || !have_entry_gap_ || !have_fast_ ||
        !have_slow_)
        return false;
    const double conv = live_gap_convergence_points();
    if (converge_points > 0.0 && conv >= converge_points)
        return true; // slow caught up by >= converge_points: take it
    if (widen_points > 0.0 && conv <= -widen_points)
        return true; // gap widened adversely by >= widen_points: cut it
    return false;
}

void MomentumArbitrageStrategy::set_momentum(double entry_points,
                                             int window_ms,
                                             double exit_points) {
    momentum_entry_points_ = entry_points > 0.0 ? entry_points : 0.0;
    momentum_exit_points_  = exit_points > 0.0 ? exit_points : 0.0;
    momentum_window_ms_    = window_ms > 0 ? window_ms : 1000;
    if (momentum_entry_points_ <= 0.0 && momentum_exit_points_ <= 0.0)
        fast_hist_.clear();
}

double MomentumArbitrageStrategy::fast_momentum_points() const noexcept {
    if (fast_hist_.size() < 2) return 0.0;
    const Px first = fast_hist_.front().mid;
    const Px last  = fast_hist_.back().mid;
    return static_cast<double>(last - first) / static_cast<double>(point_px_);
}

bool MomentumArbitrageStrategy::momentum_reversed(double exit_points) const noexcept {
    if (exit_points <= 0.0 || !pos_side_.has_value()) return false;
    const double mo = fast_momentum_points();
    // Reversal = fast now moving OPPOSITE to the position by >= exit_points.
    if (pos_side_ == Side::Buy) return mo <= -exit_points;
    if (pos_side_ == Side::Sell) return mo >= exit_points;
    return false;
}

double MomentumArbitrageStrategy::dev_metric() const {
    if (!position_aware_ || pos_side_.has_value() == false ||
        pos_entry_px_ <= 0)
        return last_gap_points_; // legacy display gap
    // Open-position exit metric in points: favourable move of the mark
    // against the entry (same sign convention as the tpsl exit path).
    const Px mark = pos_side_ == Side::Buy
                        ? (have_slow_ ? slow_.bid : 0)
                        : (have_slow_ ? slow_.ask : 0);
    if (mark <= 0) return last_gap_points_;
    const Px diff = pos_side_ == Side::Buy ? mark - pos_entry_px_
                                           : pos_entry_px_ - mark;
    return static_cast<double>(diff) / static_cast<double>(point_px_);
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
