#include "hft/strategy.hpp"

#include <cstring>
#include <utility>

namespace hft {

// Two-leg cross-broker spread — exact integer math on both legs' quotes
// (FH_RegPipe spreadA/spreadB semantics, ported to the engine side):
//   spread_b = b_.bid - a_.ask >= gap  ->  A is cheap   -> BUY at A
//   spread_a = a_.bid - b_.ask >= gap  ->  B is cheap   -> BUY at B
// Both legs' spreads must stay within max_spread_points (execution quality
// gate). The signal's venue_id routes the order to the cheap leg's executor.
TwoLegSpreadStrategy::TwoLegSpreadStrategy(std::uint32_t venue_a,
                                           std::uint32_t venue_b,
                                           const char*   symbol,
                                           std::int64_t  point_px,
                                           std::int64_t  min_gap_points,
                                           std::int64_t  max_spread_points,
                                           Lots          lot_micro)
    : venue_a_(venue_a),
      venue_b_(venue_b),
      point_px_(point_px),
      min_gap_points_(min_gap_points),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro) {
    std::strncpy(symbol_, symbol, sizeof(symbol_) - 1);
    symbol_[sizeof(symbol_) - 1] = '\0';
}

void TwoLegSpreadStrategy::on_tick(const TickData& tick) {
    if (!symbol_eq(tick.symbol, symbol_)) return;
    ++ticks_seen_;
    if (tick.venue_id == venue_a_) {
        a_ = tick;
        have_a_ = true;
        evaluate();
    } else if (tick.venue_id == venue_b_) {
        b_ = tick;
        have_b_ = true;
        evaluate();
    }
}

void TwoLegSpreadStrategy::evaluate() {
    if (!have_a_ || !have_b_ || pending_ || pair_open_) return;

    // Gap in points, measured the executable way: what you would pay on one
    // leg vs what the other leg bids. EXACT integers; floats display-only.
    const Px spread_b_gap = b_.bid - a_.ask; // BUY at A if >= gap
    const Px spread_a_gap = a_.bid - b_.ask; // BUY at B if >= gap
    last_gap_points_ = static_cast<double>(spread_b_gap) /
                       static_cast<double>(point_px_);

    const std::int64_t spread_a_points = (a_.ask - a_.bid) / point_px_;
    const std::int64_t spread_b_points = (b_.ask - b_.bid) / point_px_;
    if (spread_a_points > max_spread_points_ ||
        spread_b_points > max_spread_points_) return; // one leg too wide

    Signal sig{};
    std::strncpy(sig.symbol, symbol_, sizeof(sig.symbol) - 1);
    sig.qty = lot_micro_;

    const Px min_gap = min_gap_points_ * point_px_;
    if (spread_b_gap >= min_gap) {
        sig.venue_id        = venue_a_;       // A is the cheap leg
        sig.side            = Side::Buy;
        sig.reference_price = a_.ask;         // pay A's ask
        sig.confidence      = std::min(
            1.0, static_cast<double>(spread_b_gap) /
                     static_cast<double>(2 * min_gap));
        sig.edge_points     = static_cast<double>(spread_b_gap) /
                              static_cast<double>(point_px_);
        pending_ = sig;
        pair_kind_      = 0;                  // buy A / sell B
        pair_entry_gap_ = spread_b_gap;       // locked entry gap
    } else if (spread_a_gap >= min_gap) {
        sig.venue_id        = venue_b_;       // B is the cheap leg
        sig.side            = Side::Buy;
        sig.reference_price = b_.ask;
        sig.confidence      = std::min(
            1.0, static_cast<double>(spread_a_gap) /
                     static_cast<double>(2 * min_gap));
        sig.edge_points     = static_cast<double>(spread_a_gap) /
                              static_cast<double>(point_px_);
        pending_ = sig;
        pair_kind_      = 1;                  // buy B / sell A
        pair_entry_gap_ = spread_a_gap;
    }
}

// Combined profit of the open pair in points: the entry gap minus what it
// costs NOW to unwind both legs (buy back the sold leg + sell the bought one).
// Positive = the gap narrowed since entry. 0 while no pair is open.
double TwoLegSpreadStrategy::dev_metric() const {
    if (!pair_open_) return 0.0;
    // kind 0: long A / short B  -> unwind = buy B (ask) + sell A (bid)
    // kind 1: long B / short A  -> unwind = buy A (ask) + sell B (bid)
    const Px unwind = pair_kind_ == 0 ? (b_.ask - a_.bid)
                                      : (a_.ask - b_.bid);
    return static_cast<double>(pair_entry_gap_ - unwind) /
           static_cast<double>(point_px_);
}

std::optional<Signal> TwoLegSpreadStrategy::poll_signal() {
    return std::exchange(pending_, std::nullopt);
}

} // namespace hft