#include "hft/strategy.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace hft {

MultiLegSpreadStrategy::MultiLegSpreadStrategy(
    std::vector<MultiLegVenueSpec> venues,
    std::shared_ptr<MultiLegPairBook> book,
    const char* symbol,
    std::int64_t point_px,
    std::int64_t min_gap_points,
    std::int64_t max_spread_points,
    Lots lot_micro,
    Nanos confirm_ns)
    : venues_(std::move(venues)),
      book_(std::move(book)),
      point_px_(point_px),
      min_gap_points_(min_gap_points),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro),
      confirm_ns_(confirm_ns > 0 ? confirm_ns : 0) {
    if (!book_) book_ = std::make_shared<MultiLegPairBook>();
    legs_.resize(venues_.size());
    std::strncpy(symbol_, symbol, sizeof(symbol_) - 1);
    symbol_[sizeof(symbol_) - 1] = '\0';
}

Px MultiLegSpreadStrategy::normalize(Px px, double mult) const noexcept {
    if (mult <= 0.0 || mult == 1.0) return px;
    const double scaled = static_cast<double>(px) * mult;
    if (scaled >= static_cast<double>(std::numeric_limits<Px>::max()))
        return std::numeric_limits<Px>::max();
    if (scaled <= static_cast<double>(std::numeric_limits<Px>::min()))
        return std::numeric_limits<Px>::min();
    return static_cast<Px>(std::llround(scaled));
}

void MultiLegSpreadStrategy::on_tick(const TickData& tick) {
    if (!symbol_eq(tick.symbol, symbol_)) return;
    ++ticks_seen_;
    for (std::size_t i = 0; i < venues_.size(); ++i) {
        if (tick.venue_id == venues_[i].venue_id) {
            legs_[i].quote    = tick;
            legs_[i].norm_bid = normalize(tick.bid, venues_[i].price_multiplier);
            legs_[i].norm_ask = normalize(tick.ask, venues_[i].price_multiplier);
            legs_[i].have     = true;
            // Confirmation is timed by the tick that triggers evaluation,
            // not by the (possibly much older) cheap quote that defines the
            // spread. Otherwise a stale cheap feed could satisfy the timer.
            const Nanos ts = tick.receive_ts_ns != 0
                                 ? tick.receive_ts_ns
                                 : now_ns();
            if (ts > eval_ns_) eval_ns_ = ts;
            evaluate();
            return;
        }
    }
}

void MultiLegSpreadStrategy::evaluate() {
    if (!book_ || book_->open || pending_) return;

    std::vector<std::size_t> usable;
    usable.reserve(legs_.size());
    for (std::size_t i = 0; i < legs_.size(); ++i) {
        if (!legs_[i].have) continue;
        if (legs_[i].norm_ask <= 0 || legs_[i].norm_bid <= 0) continue;
        const Px width = legs_[i].norm_ask - legs_[i].norm_bid;
        if (width < 0) continue;
        if (width / static_cast<Px>(point_px_) > max_spread_points_)
            continue;
        usable.push_back(i);
    }
    if (usable.size() < 2) {
        cand_since_ns_ = 0;
        last_gap_points_ = 0.0;
        return;
    }

    std::size_t cheap = usable[0];
    std::size_t rich  = usable[0];
    Px best_gap = std::numeric_limits<Px>::min();
    bool found = false;
    for (const std::size_t i : usable) {
        for (const std::size_t j : usable) {
            if (i == j) continue;
            // Buy leg i at its ask, sell leg j at its bid. Both prices are in
            // the same normalized unit, so the gap is comparable across N
            // brokers (price_multiplier only changes the unit, never the
            // venue that is picked for execution).
            const Px gap = legs_[j].norm_bid - legs_[i].norm_ask;
            if (!found || gap > best_gap) {
                found    = true;
                best_gap = gap;
                cheap    = i;
                rich     = j;
            }
        }
    }

    const Px min_gap = static_cast<Px>(min_gap_points_) *
                      static_cast<Px>(point_px_);
    if (!found || best_gap < min_gap) {
        cand_since_ns_ = 0;
        return;
    }

    last_gap_points_ =
        static_cast<double>(best_gap) / static_cast<double>(point_px_);

    // Confirmation persistence (S13 GapConfirmation): the same cheap/rich
    // pair must stay above the threshold for confirm_ns_ before entry. The
    // engine receives a new tick for every quote update, so a disappearing
    // or rotating edge resets the timer.
    const Nanos now = eval_ns_ != 0 ? eval_ns_ : now_ns();
    if (confirm_ns_ > 0) {
        if (cand_since_ns_ == 0 || cand_cheap_ != cheap || cand_rich_ != rich) {
            cand_cheap_ = cheap;
            cand_rich_  = rich;
            cand_since_ns_ = now;
            return;
        }
        if (now - cand_since_ns_ < confirm_ns_) return;
    }
    cand_since_ns_ = 0;

    Signal sig{};
    std::strncpy(sig.symbol, symbol_, sizeof(sig.symbol) - 1);
    sig.venue_id        = venues_[cheap].venue_id;
    sig.hedge_venue_id  = venues_[rich].venue_id;
    sig.side            = Side::Buy; // buy the cheap leg, mirror sells rich
    sig.reference_price = legs_[cheap].quote.ask;
    sig.qty             = lot_micro_;
    sig.edge_points     = static_cast<double>(best_gap) /
                          static_cast<double>(point_px_);
    sig.confidence      = std::min(
        1.0, static_cast<double>(best_gap) /
                 static_cast<double>(2 * min_gap));
    // Persist the gap observed when the signal fired: the entry path reads
    // pair_entry_gap() after the fill (not the strategy's future seesawing
    // edge) for the journal, replay and combined-gap exit accounting.
    if (book_) book_->entry_gap = best_gap;
    pending_ = sig;
}

void MultiLegSpreadStrategy::begin_pair_venues(Px entry_gap,
                                                std::uint32_t long_venue,
                                                std::uint32_t short_venue) noexcept {
    if (!book_) return;
    if (book_->open && book_->long_venue == long_venue &&
        book_->short_venue == short_venue) {
        return; // already locked by its sibling engine
    }
    book_->open        = true;
    book_->open_legs   = 2;
    book_->entry_gap   = entry_gap;
    book_->long_venue  = long_venue;
    book_->short_venue = short_venue;
}

void MultiLegSpreadStrategy::end_pair() noexcept {
    if (!book_ || !book_->open) return;
    if (book_->open_legs > 0) --book_->open_legs;
    if (book_->open_legs > 0) return;
    book_->open        = false;
    book_->entry_gap   = 0;
    book_->long_venue  = 0;
    book_->short_venue = 0;
}


double MultiLegSpreadStrategy::dev_metric() const {
    if (!book_ || !book_->open) return 0.0;
    const Leg* long_leg  = nullptr;
    const Leg* short_leg = nullptr;
    for (std::size_t i = 0; i < venues_.size(); ++i) {
        if (venues_[i].venue_id == book_->long_venue) long_leg = &legs_[i];
        if (venues_[i].venue_id == book_->short_venue) short_leg = &legs_[i];
    }
    if (long_leg == nullptr || short_leg == nullptr || !long_leg->have ||
        !short_leg->have)
        return 0.0;
    // Unwind long at bid, short at ask; profit = entry gap - unwind gap.
    const Px unwind = short_leg->norm_ask - long_leg->norm_bid;
    return static_cast<double>(book_->entry_gap - unwind) /
           static_cast<double>(point_px_);
}

std::optional<Signal> MultiLegSpreadStrategy::poll_signal() {
    return std::exchange(pending_, std::nullopt);
}

// --- OneLegHiddenStrategy ----------------------------------------------------

OneLegHiddenStrategy::OneLegHiddenStrategy(
    std::uint32_t fast_venue,
    std::uint32_t primary_venue,
    std::uint32_t hedge_venue,
    std::shared_ptr<HiddenPairState> state,
    const char* symbol,
    std::int64_t point_px,
    std::int64_t trigger_points,
    std::int64_t max_spread_points,
    Lots lot_micro)
    : fast_venue_(fast_venue),
      primary_venue_(primary_venue),
      hedge_venue_(hedge_venue),
      state_(std::move(state)),
      point_px_(point_px),
      trigger_points_(trigger_points),
      max_spread_points_(max_spread_points),
      lot_micro_(lot_micro) {
    if (!state_) state_ = std::make_shared<HiddenPairState>();
    std::strncpy(symbol_, symbol, sizeof(symbol_) - 1);
    symbol_[sizeof(symbol_) - 1] = '\0';
}

void OneLegHiddenStrategy::on_tick(const TickData& tick) {
    if (!symbol_eq(tick.symbol, symbol_)) return;
    ++ticks_seen_;
    if (tick.venue_id == fast_venue_) {
        fast_ = tick;
        have_fast_ = true;
    } else if (tick.venue_id == primary_venue_) {
        primary_ = tick;
        have_primary_ = true;
    } else if (tick.venue_id == hedge_venue_) {
        hedge_ = tick;
        have_hedge_ = true;
    } else {
        return;
    }
    evaluate();
}

void OneLegHiddenStrategy::evaluate() {
    if (!state_ || state_->active || pending_) return;
    if (!have_fast_ || !have_primary_ || !have_hedge_) return;
    if (fast_.bid <= 0 || fast_.ask <= 0) return;
    if (fast_.ask < fast_.bid) return;
    if (primary_.ask <= primary_.bid || primary_.bid <= 0) return;
    if (hedge_.ask <= hedge_.bid || hedge_.bid <= 0) return;
    const Px fast_spread_pts =
        (fast_.ask - fast_.bid) / static_cast<Px>(point_px_);
    if (fast_spread_pts > max_spread_points_) return;
    const Px min_trigger_px = static_cast<Px>(trigger_points_) *
                              static_cast<Px>(point_px_);
    if (min_trigger_px <= 0) return;
    const Px fast_mid = (fast_.bid + fast_.ask) / 2;
    const Px primary_mid = (primary_.bid + primary_.ask) / 2;
    const Px gap = fast_mid - primary_mid;
    if (gap < min_trigger_px && gap > -min_trigger_px) return;

    const Px primary_spread_pts =
        (primary_.ask - primary_.bid) / static_cast<Px>(point_px_);
    const Px hedge_spread_pts =
        (hedge_.ask - hedge_.bid) / static_cast<Px>(point_px_);
    if (primary_spread_pts > max_spread_points_ ||
        hedge_spread_pts > max_spread_points_)
        return;

    const bool buy_primary = gap > 0;
    const Px abs_gap = buy_primary ? gap : -gap;
    last_gap_points_ =
        static_cast<double>(abs_gap) / static_cast<double>(point_px_);

    Signal sig{};
    std::strncpy(sig.symbol, symbol_, sizeof(sig.symbol) - 1);
    sig.venue_id        = primary_venue_;
    sig.hedge_venue_id  = hedge_venue_;
    sig.side            = buy_primary ? Side::Buy : Side::Sell;
    sig.reference_price = buy_primary ? primary_.ask : primary_.bid;
    sig.qty             = lot_micro_;
    sig.edge_points     = last_gap_points_;
    sig.confidence      = std::min(
        1.0, last_gap_points_ /
                 (2.0 * static_cast<double>(trigger_points_)));
    // Freeze the trigger gap for the journal / recovery entry-gap fields.
    entry_gap_ = abs_gap;
    pending_ = sig;
}

void OneLegHiddenStrategy::begin_pair() noexcept {
    if (!state_) return;
    state_->active   = true;
    state_->released = false;
}

void OneLegHiddenStrategy::begin_pair(Px entry_gap) noexcept {
    entry_gap_ = entry_gap;
    begin_pair();
}

void OneLegHiddenStrategy::release_hedge() noexcept {
    if (state_) state_->released = true;
}

void OneLegHiddenStrategy::end_pair() noexcept {
    if (!state_) return;
    state_->active   = false;
    state_->released = false;
    entry_gap_       = 0;
    pending_.reset();
}

std::optional<Signal> OneLegHiddenStrategy::poll_signal() {
    return std::exchange(pending_, std::nullopt);
}

} // namespace hft
