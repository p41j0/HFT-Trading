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
                                           Lots          lot_micro,
                                           Nanos         confirm_ns,
                                           int           pair_slots,
                                           Nanos         slot_wait_ns)
    : venue_a_(venue_a),
      venue_b_(venue_b),
      point_px_(point_px),
      min_gap_points_(min_gap_points),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro),
      confirm_ns_(confirm_ns > 0 ? confirm_ns : 0),
      slot_cap_(pair_slots < 1 ? 1 : (pair_slots > 8 ? 8 : pair_slots)),
      slot_wait_ns_(slot_wait_ns > 0 ? slot_wait_ns : 0) {
    std::strncpy(symbol_, symbol, sizeof(symbol_) - 1);
    symbol_[sizeof(symbol_) - 1] = '\0';
}

void TwoLegSpreadStrategy::on_tick(const TickData& tick) {
    if (!symbol_eq(tick.symbol, symbol_)) return;
    ++ticks_seen_;
    // Confirmation is timed by the tick that triggers evaluation, not by the
    // (possibly much older) opposite-leg quote that defines the spread.
    const Nanos ts = tick.receive_ts_ns != 0 ? tick.receive_ts_ns : now_ns();
    if (ts > eval_ns_) eval_ns_ = ts;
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
    // Sample the executable gap for momentum FIRST, before any entry gate, so
    // momentum keeps updating while a pair is already open (needed for the
    // momentum EXIT). Requires both legs' latest quotes.
    if (have_a_ && have_b_) {
        const Px sb_gap = b_.bid - a_.ask; // A->B gap (A cheap when >=0)
        last_gap_points_ = static_cast<double>(sb_gap) /
                           static_cast<double>(point_px_);
        if (momentum_window_ms_ > 0) {
            const Nanos nowm = eval_ns_ != 0 ? eval_ns_ : now_ns();
            gap_hist_.push_back({nowm, sb_gap});
            const Nanos cut =
                nowm - static_cast<Nanos>(momentum_window_ms_) * 1000000LL;
            while (!gap_hist_.empty() && gap_hist_.front().ts < cut)
                gap_hist_.erase(gap_hist_.begin());
            if (gap_hist_.size() > 4096) gap_hist_.erase(gap_hist_.begin());
        }
    }

    // S13 slots: emit a new signal while slots remain; slots=1 keeps
    // the historical one-pair-per-engine gate exactly.
    if (!have_a_ || !have_b_ || pending_ ||
        static_cast<int>(slots_.size()) >= slot_cap_) return;
    // S13 slots: allow another signal once a slot closes and the configured
    // WaitBeforeNewSlot has elapsed since the previous open.
    if (slot_wait_ns_ != 0 && last_open_ns_ != 0 &&
        eval_ns_ != 0 && eval_ns_ - last_open_ns_ < slot_wait_ns_)
        return;

    // Gap in points, measured the executable way: what you would pay on one
    // leg vs what the other leg bids. EXACT integers; floats display-only.
    const Px spread_b_gap = b_.bid - a_.ask; // BUY at A if >= gap
    const Px spread_a_gap = a_.bid - b_.ask; // BUY at B if >= gap
    // last_gap_points_ was set by the momentum sampler above.

    const std::int64_t spread_a_points = (a_.ask - a_.bid) / point_px_;
    const std::int64_t spread_b_points = (b_.ask - b_.bid) / point_px_;
    if (spread_a_points > max_spread_points_ ||
        spread_b_points > max_spread_points_) {
        // A widening book invalidates the candidate too: do not let the
        // confirmation timer survive an execution-quality gap.
        cand_since_ns_ = 0;
        cand_kind_     = -1;
        return;
    }

    const Px min_gap = min_gap_points_ * point_px_;
    int kind = -1; // 0 = A cheap, 1 = B cheap
    if (spread_b_gap >= min_gap) kind = 0;
    else if (spread_a_gap >= min_gap) kind = 1;

    // S13 GapConfirmation: the same cheap leg must stay above the threshold
    // for confirm_ns_. Rotation to the other leg, or the edge disappearing,
    // restarts the timer. The timer is stamped by eval_ns_ (the tick that
    // triggered this evaluation), never by the stale opposite quote.
    if (kind < 0) {
        cand_since_ns_ = 0;
        cand_kind_     = -1;
        return;
    }
    const Nanos now = eval_ns_ != 0 ? eval_ns_ : now_ns();
    if (confirm_ns_ > 0) {
        if (cand_since_ns_ == 0 || cand_kind_ != kind) {
            cand_kind_     = kind;
            cand_since_ns_ = now;
            return; // start (or restart) persistence
        }
        if (now - cand_since_ns_ < confirm_ns_) return;
    }
    cand_since_ns_ = 0;
    cand_kind_     = -1;

    // C: cross-venue ML gate. The engine computes a verdict for this candidate
    // (from cross-venue features) and sets it just before evaluation; if the
    // gate is on and the verdict is false, suppress this entry. Default off, so
    // behaviour is unchanged unless the operator enables it.
    if (ml_gate_on_ && !ml_verdict_) {
        ml_vetoed_ = true;
        return;
    }
    ml_vetoed_ = false;

    // Momentum entry gate: the gap must be OPENING in this direction (fast
    // divergence), not a static level. For kind 0 (A cheap) the A->B gap must
    // be widening (positive momentum); kind 1 requires the mirror (the A->B gap
    // narrowing, i.e. B becomes cheap).
    if (momentum_entry_points_ > 0.0) {
        const double gm = gap_momentum_points();
        const bool ok = (kind == 0) ? (gm >= momentum_entry_points_)
                                    : (gm <= -momentum_entry_points_);
        if (!ok) return;
    }

    Signal sig{};
    std::strncpy(sig.symbol, symbol_, sizeof(sig.symbol) - 1);
    sig.qty = lot_micro_;

    if (kind == 0) {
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
        pair_open_      = true;               // engine locks via begin_pair
    } else {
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
        pair_open_      = true;               // engine locks via begin_pair
    }
}

// Combined profit of the open pair in points: the entry gap minus what it
// costs NOW to unwind both legs (buy back the sold leg + sell the bought one).
// Positive = the gap narrowed since entry. 0 while no pair is open.
double TwoLegSpreadStrategy::dev_metric() const {
    if (slots_.empty()) return 0.0;
    // Combined profit of the NEWEST slot (display + legacy exit read path).
    // kind 0: long A / short B  -> unwind = buy B (ask) + sell A (bid)
    // kind 1: long B / short A  -> unwind = buy A (ask) + sell B (bid)
    const PairSlot& s = slots_.back();
    const Px unwind = s.kind == 0 ? (b_.ask - a_.bid)
                                  : (a_.ask - b_.bid);
    return static_cast<double>(s.entry_gap - unwind) /
           static_cast<double>(point_px_);
}

std::optional<Signal> TwoLegSpreadStrategy::poll_signal() {
    return std::exchange(pending_, std::nullopt);
}

void TwoLegSpreadStrategy::set_momentum(double entry_points, int window_ms,
                                        double exit_points) {
    momentum_entry_points_ = entry_points > 0.0 ? entry_points : 0.0;
    momentum_exit_points_  = exit_points > 0.0 ? exit_points : 0.0;
    momentum_window_ms_    = window_ms > 0 ? window_ms : 1000;
    if (momentum_entry_points_ <= 0.0 && momentum_exit_points_ <= 0.0)
        gap_hist_.clear();
}

double TwoLegSpreadStrategy::gap_momentum_points() const noexcept {
    if (gap_hist_.size() < 2) return 0.0;
    const Px first = gap_hist_.front().gap;
    const Px last  = gap_hist_.back().gap;
    return static_cast<double>(last - first) / static_cast<double>(point_px_);
}

bool TwoLegSpreadStrategy::momentum_reversed(double exit_points) const noexcept {
    if (exit_points <= 0.0 || slots_.empty()) return false;
    const double gm = gap_momentum_points();
    // The pair profits when the gap CLOSES. For kind 0 (long A/short B) profit
    // is entry - unwind, which grows as the A->B gap shrinks => gap momentum
    // turning negative means convergence started. Mirror for kind 1.
    const int kind = slots_.back().kind;
    if (kind == 0) return gm <= -exit_points;
    return gm >= exit_points;
}

} // namespace hft