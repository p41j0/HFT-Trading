#pragma once
// Strategy engine interfaces + the MVP strategies:
//   MomentumArbitrageStrategy — 1LEG latency arbitrage (fast vs slow venue)
//   MeanReversionStrategy     — single-venue rolling-mean deviation
//   TwoLegSpreadStrategy      — 2LEG cross-broker spread (buy at the cheap leg)
// All price math is exact fixed-point (Px @ 1e-8, points = Px units).
#include "types.hpp"
#include "hft/gap_engine.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace hft {

// Decision emitted by a strategy; consumed by the risk manager, then execution.
struct Signal {
    std::uint32_t venue_id        = 0;   // venue to execute on
    Side          side            = Side::Buy;
    char          symbol[12]      = {};
    Lots          qty             = 0;   // micro-lots
    Px            reference_price = 0;
    double        confidence      = 0.0; // 0..1
    // S10: edge available when the signal fired, in points (gap for the
    // arbitrage families, deviation for meanrev). 0 = not reported; the
    // engine then falls back to its configured minimum gap.
    double        edge_points     = 0.0;
    // S14 MultiLegSpread: venue that must take the opposite leg. 0 = derive
    // the hedge venue from the strategy/engine pairing (classic TwoLeg).
    std::uint32_t hedge_venue_id  = 0;
    // A3: the reference (signal) price the TP/SL anchor can use instead of the
    // actual entry fill. 0 = not reported; the engine then anchors on entry.
    Px            signal_px       = 0;
};

class IStrategy {
public:
    virtual ~IStrategy() = default;

    // Feed a tick; strategies keep internal per-venue state and emit at most
    // one pending signal at a time.
    virtual void on_tick(const TickData& tick) = 0;

    // Take the pending signal, if any (clears it).
    virtual std::optional<Signal> poll_signal() = 0;

    // Distance metric in points for exit logic (e.g. mean deviation for
    // meanrev, venue gap for momentum). 0 by default.
    virtual double dev_metric() const { return 0.0; }

    // Position awareness hook (main feeds it from the engine's keeper before
    // each tick). net_lots_micro is the signed engine position (+ long,
    // - short) in micro-lots; 0 = flat. Default ignores it: strategies that
    // never call it keep their legacy behaviour exactly.
    virtual void on_position(Lots net_lots_micro) noexcept { (void)net_lots_micro; }

    // A2: exit-side spread gate. True when an exit may be attempted at the
    // current quotes; false while a book is abnormally wide (the engine then
    // holds a TP/gap close but never a stop-loss). Default true so strategies
    // without a spread model keep their behaviour; Momentum/TwoLeg/MultiLeg
    // override it with their per-leg spread caps.
    virtual bool exit_spread_ok() const noexcept { return true; }

    // A4: active close-gap exit. True when the position's favourable move since
    // entry has reached `close_gap_points`. This is a TP-style active exit: it
    // follows the MinOrderTime/random hold policy and never blocks a stop-loss.
    // Default false (no gap-convergence exit).
    virtual bool close_gap_hit(double close_gap_points) const noexcept {
        (void)close_gap_points;
        return false;
    }

    // Symbol this strategy trades (TickData symbol).
    virtual const char* symbol_name() const = 0;
};

// One-leg momentum arbitrage: when the fast (leading) venue diverges from
// the slow (lagging) venue by >= min_gap points (EXACT integer math in Px
// units), expect the slow venue to catch up and trade in the direction of
// the fast move. Parameters mirror westernpips main.xml: MinimumLevel,
// MaxSpread, Point, Lot plus the WP7 cost model:
//   signal_mode 0 = mid/mid divergence
//   signal_mode 1 = tradable prices:
//                   Buy  gap = fast.bid - slow.ask
//                   Sell gap = fast.ask - slow.bid
//   commission_points = round-trip commission in points; the entry threshold
//   is min_gap + current slow spread + commission, so a signal only fires
//   when the edge covers real execution cost.
class MomentumArbitrageStrategy final : public IStrategy {
public:
    MomentumArbitrageStrategy(std::uint32_t fast_venue,
                              std::uint32_t slow_venue,
                              const char*   symbol,
                              std::int64_t  point_px,           // 0.00001 -> 1000
                              std::int64_t  min_gap_points,     // MinimumLevel (25)
                              std::int64_t  max_spread_points,  // MaxSpread (20)
                              Lots          lot_micro,          // main.xml Lot (0.01 -> 1)
                              int           signal_mode = 1,
                              double        commission_points = 0.0);

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    // Exposed for tests / dashboards.
    double last_gap_points() const noexcept { return last_gap_points_; }
    double last_buy_gap_points() const noexcept { return last_buy_gap_points_; }
    double last_sell_gap_points() const noexcept { return last_sell_gap_points_; }
    double last_threshold_points() const noexcept { return last_threshold_points_; }
    int    signal_mode() const noexcept { return signal_mode_; }
    double min_gap_points() const noexcept {
        return static_cast<double>(min_gap_points_);
    }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }
    // Use venue depth microprice instead of the simple mid when available.
    void set_microprice(bool v) noexcept { use_microprice_ = v; }
    bool uses_microprice() const noexcept { return use_microprice_; }
    // Position awareness (position_aware=true): while a net position is
    // open, same-direction re-entries stay allowed (stacking) but an
    // OPPOSITE-side signal is suppressed instead of silently reversing the
    // book, and dev_metric() reports the open position's gap-vs-entry so the
    // existing tpsl exit closes it. Legacy behaviour (default false) is the
    // historical reverse-on-opposite-signal semantics.
    void set_position_aware(bool v) noexcept { position_aware_ = v; }
    bool position_aware() const noexcept { return position_aware_; }
    // Entry price of the open position (0 = flat): main feeds the keeper's
    // avg_entry so the exit metric reflects the real fill.
    void set_position_entry(Px entry_px) noexcept { pos_entry_px_ = entry_px; }
    // S16 OneLegMulti: additional FAST reference providers. The primary fast
    // venue always stays first; execution remains on the slow venue only.
    void set_fast_venues(std::vector<std::uint32_t> venues);
    const std::vector<std::uint32_t>& fast_venues() const noexcept {
        return fast_venues_;
    }
    // Reference-only SIGNAL providers: they refresh the fast reference (and
    // therefore the gap) but can never become the execution venue.
    void set_signal_venues(std::vector<std::uint32_t> venues);
    const std::vector<std::uint32_t>& signal_venues() const noexcept {
        return signal_venues_;
    }
    Px   last_fast_bid() const noexcept { return have_fast_ ? fast_.bid : 0; }
    Px   last_fast_ask() const noexcept { return have_fast_ ? fast_.ask : 0; }
    Px   last_slow_bid() const noexcept { return have_slow_ ? slow_.bid : 0; }
    void on_position(Lots net_lots_micro) noexcept override;
    double dev_metric() const override; // open-position gap-vs-entry (points)
    Px   last_slow_ask() const noexcept { return have_slow_ ? slow_.ask : 0; }
    const char* symbol_name() const override { return symbol_; }

    // S4 cost-aware gap engine. Defaults reproduce the legacy threshold
    // (min gap + slow spread + commission); every extra filter is opt-in.
    void configure_gap(const GapEngineConfig& config) {
        gap_.configure(config);
    }
    void reset_gap() { gap_.reset(); }
    const GapEngine& gap_engine() const noexcept { return gap_; }
    GapBlock gap_block() const noexcept { return gap_.last_block(); }
    double gap_fast_coef() const noexcept { return gap_.fast_coef(); }
    double gap_avg_fast_spread_points() const noexcept {
        return gap_.avg_fast_spread_points(point_px_);
    }
    double gap_avg_slow_spread_points() const noexcept {
        return gap_.avg_slow_spread_points(point_px_);
    }
    std::int64_t gap_shift_bid_px() const noexcept {
        return gap_.shift_bid_px();
    }
    std::int64_t gap_shift_ask_px() const noexcept {
        return gap_.shift_ask_px();
    }
    // S4 exit filter: false while a spread limit is breached (entry filters
    // and feed health never block exits).
    bool exit_spread_ok() const noexcept override {
        return gap_.exit_allowed(fast_, slow_, point_px_);
    }

    // A4: gap-convergence exit. dev_metric() is the open position's favourable
    // move in points (gap narrowed toward entry), so a hit means it reached the
    // configured close-gap target.
    bool close_gap_hit(double close_gap_points) const noexcept override {
        return close_gap_points > 0.0 && dev_metric() >= close_gap_points;
    }

    // OneLeg gap-convergence exit (the intended OneLeg semantic): measure the
    // LIVE fast-vs-slow gap (mid-to-mid, signed in the entry's favour) and close
    // when it has CONTRACTED from the entry gap by `converge_points`, i.e. the
    // slow venue caught up to the fast move. `widen_points` (optional) is a
    // gap-based stop: close when the gap instead WIDENED by that many points
    // (adverse move), regardless of PnL. Both 0 => disabled.
    // Returns true when the position should close now.
    bool gap_converged(double converge_points, double widen_points) const noexcept;

    // Live fast-vs-slow edge in points, signed so that a positive value means
    // the gap moved in the position's favour since entry (slow caught up). 0 if
    // flat / no quotes.
    double live_gap_convergence_points() const noexcept;

    // Momentum model. Entry(fast) impulse and exit(reversal) based, rather than
    // level/TP/SL. All in points over `window_ms`.
    //  - entry_points: require |fast move| >= this in the trade direction before
    //    firing (impulse). 0 = off (level-only entry, legacy).
    //  - exit_points: close the position when fast momentum reverses against it
    //    by at least this many points (momentum exhausted). 0 = off.
    void set_momentum(double entry_points, int window_ms, double exit_points);
    // Fast mid change over the configured window, in points (signed).
    double fast_momentum_points() const noexcept;
    // True when fast momentum, measured over the window, opposes the OPEN
    // position's side by >= `exit_points` (momentum reversal => exit).
    bool momentum_reversed(double exit_points) const noexcept;

private:
    void evaluate(Nanos now);

    std::uint32_t fast_venue_;
    std::uint32_t slow_venue_;
    std::vector<std::uint32_t> fast_venues_;
    std::vector<std::uint32_t> signal_venues_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  min_gap_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;
    bool          use_microprice_ = false;
    GapEngine     gap_;

    bool     have_fast_ = false;
    bool     have_slow_ = false;
    TickData fast_{};
    TickData slow_{};

    double                last_gap_points_ = 0.0;      // display-only (mid)
    double                last_buy_gap_points_ = 0.0;  // tradable buy gap
    double                last_sell_gap_points_ = 0.0; // tradable sell gap
    double                last_threshold_points_ = 0.0;
    int                   signal_mode_ = 1;
    double                commission_points_ = 0.0;
    std::uint64_t         ticks_seen_      = 0;
    std::optional<Signal> pending_;

    // Position-aware mode state (fed by main from the engine keeper).
    bool          position_aware_   = false;
    Lots          net_lots_         = 0;   // signed micro-lots, 0 = flat
    std::optional<Side> pos_side_   = std::nullopt; // open position side
    Px            pos_entry_px_     = 0;   // keeper avg entry at last update
    bool          pos_exit_hint_    = false; // opposite signal suppressed
    // OneLeg gap-convergence exit: the entry gap (fast-slow, signed) captured
    // when the position opened, so convergence can be measured mean-revertibly.
    double        entry_gap_signed_ = 0.0;   // points, sign = position direction
    bool          have_entry_gap_   = false;

    // Momentum model state: rolling fast mid samples for impulse/reversal.
    struct FastSample { Nanos ts; Px mid; };
    std::vector<FastSample> fast_hist_;
    double momentum_entry_points_ = 0.0;
    double momentum_exit_points_  = 0.0;
    int    momentum_window_ms_    = 1000;
};

// S14 MultiLegSpread: one synthetic spread over N broker feeds. All legs are
// quoted with the same fixed-point scale (optional per-leg price_multiplier
// normalises a venue that quotes in a different price unit). Entry picks the
// cheapest ask and the richest bid; execution is BUY on the cheap venue plus a
// mirrored SELL on the rich venue (Signal::hedge_venue_id). Additional legs
// are references: they improve venue selection without adding unhedged
// exposure. pair_state is shared by every engine of the same symbol so only
// one pair can be opened/closed as a unit.
struct MultiLegVenueSpec {
    std::uint32_t venue_id         = 0;
    double        price_multiplier = 1.0; // normalized_px = raw_px * multiplier
};

struct MultiLegPairBook {
    bool          open       = false;
    int           open_legs  = 0;
    Px            entry_gap  = 0;
    std::uint32_t long_venue = 0;
    std::uint32_t short_venue = 0;
};

class MultiLegSpreadStrategy final : public IStrategy {
public:
    MultiLegSpreadStrategy(std::vector<MultiLegVenueSpec> venues,
                           std::shared_ptr<MultiLegPairBook> book,
                           const char*   symbol,
                           std::int64_t  point_px,
                           std::int64_t  min_gap_points,
                           std::int64_t  max_spread_points,
                           Lots          lot_micro,
                           Nanos         confirm_ns = 0);

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    double dev_metric() const override; // combined pair profit in points
    const char* symbol_name() const override { return symbol_; }

    // A2: hold a TP/gap close while any leg's spread exceeds the per-leg cap.
    // A stop-loss is never gated here.
    bool exit_spread_ok() const noexcept override {
        if (max_spread_points_ <= 0 || point_px_ <= 0) return true;
        for (const auto& leg : legs_) {
            if (!leg.have) continue;
            if ((leg.quote.ask - leg.quote.bid) >
                max_spread_points_ * point_px_)
                return false;
        }
        return true;
    }

    // A4: combined-gap convergence exit for the live pair.
    bool close_gap_hit(double close_gap_points) const noexcept override {
        return close_gap_points > 0.0 && pair_open() &&
               dev_metric() >= close_gap_points;
    }
    double last_gap_points() const noexcept { return last_gap_points_; }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }
    bool pair_open() const noexcept { return book_ && book_->open; }
    Px   pair_entry_gap() const noexcept {
        return book_ ? book_->entry_gap : 0;
    }
    int pair_kind() const noexcept { return 0; } // long cheap / short rich
    std::uint32_t pair_long_venue() const noexcept {
        return book_ ? book_->long_venue : 0;
    }
    std::uint32_t pair_short_venue() const noexcept {
        return book_ ? book_->short_venue : 0;
    }
    const std::vector<MultiLegVenueSpec>& venues() const noexcept {
        return venues_;
    }
    // Lock a RESTORED pair (venue ids come from the journal).
    void begin_pair_venues(Px entry_gap, std::uint32_t long_venue,
                           std::uint32_t short_venue) noexcept;
    void end_pair() noexcept;

private:
    struct Leg {
        TickData quote{};
        Px       norm_bid = 0;
        Px       norm_ask = 0;
        bool     have     = false;
    };
    void evaluate();
    Px normalize(Px px, double mult) const noexcept;

    std::vector<MultiLegVenueSpec> venues_;
    std::shared_ptr<MultiLegPairBook> book_;
    std::vector<Leg> legs_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  min_gap_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;
    Nanos         confirm_ns_;
    std::size_t   cand_cheap_ = 0;
    std::size_t   cand_rich_  = 0;
    Nanos         cand_since_ns_ = 0;
    Nanos         eval_ns_ = 0; // timestamp of the tick that triggered evaluate()
    double        last_gap_points_ = 0.0;
    std::uint64_t ticks_seen_ = 0;
    std::optional<Signal> pending_;
};

// S15 OneLegHidden: two SLOW brokers + one FAST trigger. Entry opens the
// primary slow leg and the opposite hedge leg on the second slow broker at the
// same time (hidden: net exposure ~0). After hidden_release_ns the hedge leg is
// closed and the primary leg is left running as a normal one-leg position, so
// the broker only ever sees a one-leg entry for the final directional trade.
struct HiddenPairState {
    bool active   = false;
    bool released = false;
};

class OneLegHiddenStrategy final : public IStrategy {
public:
    OneLegHiddenStrategy(std::uint32_t fast_venue,
                         std::uint32_t primary_venue,
                         std::uint32_t hedge_venue,
                         std::shared_ptr<HiddenPairState> state,
                         const char*   symbol,
                         std::int64_t  point_px,
                         std::int64_t  trigger_points,
                         std::int64_t  max_spread_points,
                         Lots          lot_micro);

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    double dev_metric() const override { return 0.0; }
    const char* symbol_name() const override { return symbol_; }
    double last_gap_points() const noexcept { return last_gap_points_; }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }
    std::uint32_t fast_venue() const noexcept { return fast_venue_; }
    std::uint32_t primary_venue() const noexcept { return primary_venue_; }
    std::uint32_t hedge_venue() const noexcept { return hedge_venue_; }
    bool pair_open() const noexcept { return state_ && state_->active; }
    bool released() const noexcept { return state_ && state_->released; }
    Px   pair_entry_gap() const noexcept { return entry_gap_; }

    // Main's pair-lock / release / flat handshake.
    void begin_pair() noexcept;
    void begin_pair(Px entry_gap) noexcept;
    void release_hedge() noexcept;
    void end_pair() noexcept;

private:
    void evaluate();

    std::uint32_t fast_venue_;
    std::uint32_t primary_venue_;
    std::uint32_t hedge_venue_;
    std::shared_ptr<HiddenPairState> state_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  trigger_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;
    Px            entry_gap_ = 0;
    double        last_gap_points_ = 0.0;
    std::uint64_t ticks_seen_ = 0;

    bool     have_fast_ = false;
    bool     have_primary_ = false;
    bool     have_hedge_ = false;
    TickData fast_{};
    TickData primary_{};
    TickData hedge_{};
    std::optional<Signal> pending_;
};

// Two-leg cross-broker spread (FH_RegPipe-style spreadA/spreadB, exact Px):
// when leg B's bid exceeds leg A's ask by >= min_gap points, leg A is the
// cheap side -> BUY at leg A (expect convergence); symmetrically BUY at leg B
// when A leads upward. The signal carries the venue to execute on, so
// per-venue engines pick up only their own side.
//
// Hedge pairing: after the engine opens BOTH legs (buy cheap + mirror sell),
// it calls begin_pair() — the strategy freezes the entry gap and dev_metric()
// becomes the COMBINED PROFIT in points (entry gap minus the current unwind
// cost), positive when the gap narrows. exit_mode "combined_gap" exits the
// whole pair on that number (target / widening stop). end_pair() re-arms
// entry detection.
class TwoLegSpreadStrategy final : public IStrategy {
public:
    // S13 slots/grid: up to `pair_slots` live pairs per symbol. The pair
    // book is keyed by the engine's primary order id so each slot exits on
    // its own combined gap; a new slot additionally waits `slot_wait_ns`
    // since the previous open (WaitBeforeNewSlot). Defaults keep the
    // historical one-pair-per-engine behaviour exactly.
    struct PairSlot {
        std::uint64_t pair_id      = 0; // primary engine order id
        int           kind         = 0; // 0 = A cheap, 1 = B cheap
        Px            entry_gap    = 0; // locked entry gap in Px
    };
    TwoLegSpreadStrategy(std::uint32_t venue_a,       // broker A (venue 2)
                         std::uint32_t venue_b,       // broker B (venue 3)
                         const char*   symbol,
                         std::int64_t  point_px,
                         std::int64_t  min_gap_points,    // InpSelisih (0.80 -> pts)
                         std::int64_t  max_spread_points, // both legs
                         Lots          lot_micro,
                         Nanos         confirm_ns = 0,    // S13 GapConfirmation
                         int           pair_slots = 1,    // S13 slots
                         Nanos         slot_wait_ns = 0); // S13 WaitBeforeNewSlot

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    double        last_gap_points() const noexcept { return last_gap_points_; }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }

    // C (cross-venue ML gate): when enabled, a candidate gap signal is only
    // emitted if an external scorer's verdict (for the CURRENT candidate)
    // returns true. The scorer keyed by tick would be heavy; instead the
    // engine sets the latest verdict per call via set_ml_verdict() right
    // before the strategy evaluates on the tick that can fire. Default off.
    void set_ml_gate(bool on) noexcept { ml_gate_on_ = on; }
    bool ml_gate_enabled() const noexcept { return ml_gate_on_; }
    void set_ml_verdict(bool allow) noexcept { ml_verdict_ = allow; }
    // True when a gap candidate exists but the last verdict blocked it (so the
    // engine/UI can count vetoes). Built for observability, not trading.
    bool last_candidate_vetoed() const noexcept { return ml_vetoed_; }
    // Use venue depth microprice instead of the simple mid when available.
    void set_microprice(bool v) noexcept { use_microprice_ = v; }
    bool uses_microprice() const noexcept { return use_microprice_; }
    // leg quote accessors (UI processor cards)
    Px   last_a_bid() const noexcept { return have_a_ ? a_.bid : 0; }
    Px   last_a_ask() const noexcept { return have_a_ ? a_.ask : 0; }
    Px   last_b_bid() const noexcept { return have_b_ ? b_.bid : 0; }
    Px   last_b_ask() const noexcept { return have_b_ ? b_.ask : 0; }
    // locked entry gap in POINTS (not raw Px)
    double pair_entry_gap_pts() const noexcept {
        return static_cast<double>(pair_entry_gap_) /
               static_cast<double>(point_px_);
    }
    // Combined profit of the open pair in points (0 while no pair is open).
    double dev_metric() const override;
    const char* symbol_name() const override { return symbol_; }

    // A2: hold a TP/gap close while either leg's spread exceeds the per-leg
    // cap (max_spread_points_). A stop-loss is never gated here.
    bool exit_spread_ok() const noexcept override {
        if (max_spread_points_ <= 0 || point_px_ <= 0) return true;
        if (have_a_ && (a_.ask - a_.bid) >
                          max_spread_points_ * point_px_)
            return false;
        if (have_b_ && (b_.ask - b_.bid) >
                          max_spread_points_ * point_px_)
            return false;
        return true;
    }

    // A4: combined-gap convergence exit for the single live pair. Only valid
    // while exactly one pair is open; the engine refuses use_close_gap with
    // pair_slots > 1 (no per-slot ticket mapping).
    bool close_gap_hit(double close_gap_points) const noexcept override {
        return close_gap_points > 0.0 && slots_.size() == 1 &&
               dev_metric() >= close_gap_points;
    }

    // Momentum model over the GAP itself (TwoLeg). Entry requires the
    // executable gap to be OPENING (fast divergence) by >= entry_points over
    // window_ms; exit closes when the gap momentum REVERSES (gap starts closing)
    // by >= exit_points, i.e. the convergence has begun — momentum exhaustion,
    // not a TP/SL. 0 = off (legacy level/gap exit).
    void set_momentum(double entry_points, int window_ms, double exit_points);
    double gap_momentum_points() const noexcept;
    bool momentum_reversed(double exit_points) const noexcept;

    // Hedge-pair lifecycle (called by main once the pair is live / closed).
    void begin_pair() { open_slot(0, 0, 0); }
    // R-01: restore a pair journaled before a restart, including its locked
    // entry gap so the combined exit remains correct.
    void begin_pair(int kind, Px entry_gap) noexcept {
        open_slot(0, kind, entry_gap);
    }
    // S13 slots: pair id keyed slot book. id 0 collapses to the legacy
    // single pair (a second open with id 0 is refused while one is live).
    void begin_pair(std::uint64_t pair_id, int kind, Px entry_gap) noexcept {
        open_slot(pair_id, kind, entry_gap);
    }
    void end_pair() { slots_.clear(); }
    void end_pair(std::uint64_t pair_id) noexcept {
        for (std::size_t i = 0; i < slots_.size(); ++i)
            if (slots_[i].pair_id == pair_id || pair_id == 0) {
                slots_.erase(slots_.begin() +
                             static_cast<std::ptrdiff_t>(i));
                return;
            }
    }
    // Newest slot's kind/gap keep the legacy accessors meaningful; the
    // combined-exit path reads the slot matching its pair id through
    // slot_kind()/slot_entry_gap().
    int pair_kind() const noexcept {
        return slots_.empty() ? 0 : slots_.back().kind;
    }
    Px pair_entry_gap() const noexcept {
        return slots_.empty() ? 0 : slots_.back().entry_gap;
    }
    bool pair_open() const noexcept { return !slots_.empty(); }
    int  slot_kind(std::uint64_t pair_id) const noexcept {
        for (const auto& s : slots_)
            if (s.pair_id == pair_id) return s.kind;
        return slots_.empty() ? 0 : slots_.back().kind;
    }
    Px slot_entry_gap(std::uint64_t pair_id) const noexcept {
        for (const auto& s : slots_)
            if (s.pair_id == pair_id) return s.entry_gap;
        return slots_.empty() ? 0 : slots_.back().entry_gap;
    }
    std::size_t slot_count() const noexcept { return slots_.size(); }
    int         slot_cap()    const noexcept { return slot_cap_; }

private:
    void open_slot(std::uint64_t pair_id, int kind, Px entry_gap) noexcept {
        // id 0 keeps the legacy single-pair contract: a second open with
        // id 0 while one is live would double-count the same unnamed pair.
        // Legacy begin_pair() passes kind=0/gap=0: keep the values captured
        // at signal emission instead of overwriting the locked gap with 0.
        if (!slots_.empty()) {
            if (pair_id == 0) return;
            for (const auto& s : slots_)
                if (s.pair_id == pair_id) return; // already tracked
            if (static_cast<int>(slots_.size()) >= slot_cap_) return;
        }
        PairSlot slot{pair_id, kind, entry_gap};
        if (slots_.empty() && pair_id == 0) {
            slot.kind = pair_kind_;
            slot.entry_gap = pair_entry_gap_;
            if (slot.entry_gap == 0) slot.entry_gap = entry_gap;
        }
        if (slot.entry_gap == 0 && entry_gap == 0 && !slots_.empty()) {
            slot.entry_gap = slots_.back().entry_gap;
        }
        slots_.push_back(slot);
        last_open_ns_ = eval_ns_ != 0 ? eval_ns_ : last_open_ns_;
        pair_open_    = true;
    }

public:

private:
    void evaluate();

    std::uint32_t venue_a_;
    std::uint32_t venue_b_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  min_gap_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;

    bool     have_a_ = false;
    bool     have_b_ = false;
    TickData a_{};
    TickData b_{};

    double                last_gap_points_ = 0.0; // display-only
    std::uint64_t         ticks_seen_      = 0;
    std::optional<Signal> pending_;

    // hedge pair state: S13 slot book keyed by engine order id. A signal is
    // emitted only while slots_.size() < slot_cap_ and the wait has elapsed.
    std::vector<PairSlot> slots_;
    int                   slot_cap_     = 1;
    Nanos                 slot_wait_ns_ = 0;
    Nanos                 last_open_ns_ = 0;
    bool        pair_open_       = false; // legacy mirror of !slots_.empty()
    int         pair_kind_       = 0; // 0 = A cheap (buy A/sell B), 1 = B cheap
    Px          pair_entry_gap_  = 0; // locked entry gap in Px
    bool        use_microprice_ = false;

    // S13 PairSpec GapConfirmation: the same cheap leg must stay above the
    // threshold for confirm_ns_ before entry. Timed by the tick that triggers
    // evaluation, not by the older quote of the opposite leg.
    Nanos        confirm_ns_     = 0;
    Nanos        eval_ns_        = 0;
    Nanos        cand_since_ns_  = 0;
    int          cand_kind_      = -1; // 0 = A cheap, 1 = B cheap

    // C: cross-venue ML gate (opt-in). When on, a confirmed candidate is only
    // emitted if ml_verdict_ is true for this evaluation.
    bool         ml_gate_on_ = false;
    bool         ml_verdict_ = true;
    bool         ml_vetoed_  = false;

    // Momentum model over the executable gap (signed: + = gap_a_gap widening
    // toward "A cheap"). Rolling samples let entry require divergence and exit
    // require reversal.
    struct GapSample { Nanos ts; Px gap; };
    std::vector<GapSample> gap_hist_;
    double       momentum_entry_points_ = 0.0;
    double       momentum_exit_points_  = 0.0;
    int          momentum_window_ms_    = 1000;
};

// Mean reversion on a single venue stream: rolling window of mid prices;
// when the latest mid deviates from the rolling mean by >= entry deviation
// points, trade TOWARD the mean (BUY below, SELL above). Exact Px math.
class MeanReversionStrategy final : public IStrategy {
public:
    MeanReversionStrategy(std::uint32_t venue,       // tick source venue
                          const char*   symbol,
                          std::int64_t  point_px,
                          std::int64_t  entry_dev_points, // deviation to enter
                          Lots          lot_micro,
                          std::size_t   window);          // rolling window (ticks)

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    double        last_dev_points() const noexcept { return last_dev_points_; }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }
    // Use venue depth microprice instead of the simple mid when available.
    void set_microprice(bool v) noexcept { use_microprice_ = v; }
    bool uses_microprice() const noexcept { return use_microprice_; }
    double dev_metric() const override { return last_dev_points_; }
    const char* symbol_name() const override { return symbol_; }

private:
    void evaluate();

    std::uint32_t venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  entry_dev_points_;
    Lots          lot_micro_;
    std::size_t   window_;

    std::vector<Px> ring_;
    std::size_t     head_    = 0;
    std::size_t     filled_  = 0;
    std::int64_t    sum_     = 0;

    double        last_dev_points_ = 0.0;
    std::uint64_t ticks_seen_      = 0;
    std::optional<Signal> pending_;
    bool          use_microprice_ = false;
};

// Breakout on a single venue stream: once a rolling window of mids is
// established, a move of >= breakout_points beyond the window high/low emits
// a momentum signal in that direction; the window resets so one range yields
// one entry. Spread above max_spread_points blocks the signal.
class BreakoutStrategy final : public IStrategy {
public:
    BreakoutStrategy(std::uint32_t venue, const char* symbol,
                     std::int64_t point_px, std::int64_t breakout_points,
                     std::int64_t max_spread_points, Lots lot_micro,
                     std::size_t window = 32);

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    double dev_metric() const override { return last_break_points_; }
    const char* symbol_name() const override { return symbol_; }

private:
    std::uint32_t venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  breakout_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;
    std::size_t   window_;
    std::vector<Px> ring_;
    std::size_t   filled_ = 0;
    double        last_break_points_ = 0.0;
    bool          pending_ = false;
    Signal        pending_sig_{};
};

// Imbalance scalper: fires when the depth imbalance is extreme and the
// spread is tight; direction follows the heavy side (bid-heavy -> BUY).
class ImbalanceScalperStrategy final : public IStrategy {
public:
    ImbalanceScalperStrategy(std::uint32_t venue, const char* symbol,
                             std::int64_t point_px, double threshold,
                             std::int64_t max_spread_points, Lots lot_micro);
    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;
    double dev_metric() const override { return last_imb_ * 100.0; }
    const char* symbol_name() const override { return symbol_; }

private:
    std::uint32_t venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    double        threshold_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;
    double        last_imb_ = 0.0;
    std::optional<Signal> pending_;
};

// Lead-lag: trade the slow venue only when the fast venue's lead over it has
// PERSISTED for N consecutive slow prints (filters one-tick noise of momentum).
class LeadLagStrategy final : public IStrategy {
public:
    LeadLagStrategy(std::uint32_t fast_venue, std::uint32_t slow_venue,
                    const char* symbol, std::int64_t point_px,
                    std::int64_t min_gap_points, std::int64_t max_spread_points,
                    Lots lot_micro, int confirm_ticks = 3);
    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;
    double dev_metric() const override { return last_gap_points_; }
    const char* symbol_name() const override { return symbol_; }
private:
    void evaluate();
    std::uint32_t fast_venue_, slow_venue_;
    char          symbol_[12];
    std::int64_t  point_px_, min_gap_points_, max_spread_points_;
    Lots          lot_micro_;
    int           confirm_;
    int           run_ = 0;
    int           run_dir_ = 0;
    bool          have_fast_ = false, have_slow_ = false;
    TickData      fast_{}, slow_{};
    double        last_gap_points_ = 0.0;
    std::optional<Signal> pending_;
};

// Lead-lag persistence: a lead is tradable only after the fast venue has
// printed the same direction for N updates inside a rolling window. Unlike
// LeadLagStrategy (slow-print confirmation), this counts fast prints and
// applies quote-age, cost, and lead-decay exit rules.
class LeadLagPersistenceStrategy final : public IStrategy {
public:
    LeadLagPersistenceStrategy(std::uint32_t fast_venue,
                               std::uint32_t slow_venue, const char* symbol,
                               std::int64_t point_px,
                               std::int64_t min_gap_points,
                               std::int64_t max_spread_points, Lots lot_micro,
                               int persist_prints, int persist_window_ms,
                               int quote_max_age_ms, int signal_mode,
                               double commission_points,
                               double slippage_buffer_points,
                               double lead_decay_points);
    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;
    void on_position(Lots net_lots_micro) noexcept override;
    bool exit_spread_ok() const noexcept override;
    double dev_metric() const override { return last_gap_points_; }
    const char* symbol_name() const override { return symbol_; }

    // Position-relative lead (points): long uses fast-slow, short uses
    // slow-fast. 0 when flat or without both quotes.
    double position_lead_points() const noexcept;
    // True when an open position's favourable lead has decayed to the
    // configured threshold (or below). The engine treats this as an
    // edge-loss exit, not as a stop-loss.
    bool lead_decay_hit() const noexcept;

private:
    void evaluate(Nanos now);
    void reset_run() noexcept;
    void update_metric() noexcept;
    bool quotes_fresh(Nanos now) const noexcept;

    std::uint32_t fast_venue_, slow_venue_;
    char          symbol_[12];
    std::int64_t  point_px_, min_gap_points_, max_spread_points_;
    Lots          lot_micro_;
    int           persist_prints_;
    int           persist_window_ms_;
    int           quote_max_age_ms_;
    int           signal_mode_;
    double        commission_points_;
    double        slippage_buffer_points_;
    double        lead_decay_points_;

    bool      have_fast_ = false, have_slow_ = false;
    TickData  fast_{}, slow_{};
    Nanos     last_fast_ns_ = 0, last_slow_ns_ = 0;
    int       run_ = 0;
    int       run_dir_ = 0;
    Nanos     run_first_ns_ = 0;
    double    last_gap_points_ = 0.0;
    std::optional<Side> pos_side_;
    std::optional<Signal> pending_;
};

// Range fade: fade a move beyond the rolling high/low band (counter-trend)
// instead of chasing the breakout; one entry per range reset.
class RangeFadeStrategy final : public IStrategy {
public:
    RangeFadeStrategy(std::uint32_t venue, const char* symbol,
                      std::int64_t point_px, std::int64_t band_points,
                      std::int64_t max_spread_points, Lots lot_micro,
                      std::size_t window = 24);
    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;
    double dev_metric() const override { return last_fade_points_; }
    const char* symbol_name() const override { return symbol_; }

private:
    std::uint32_t venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  band_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;
    std::size_t   window_;
    std::vector<Px> ring_;
    double        last_fade_points_ = 0.0;
    std::optional<Signal> pending_;
};

// Microprice reversion: when the depth microprice deviates from the plain mid
// (imbalance stretched), trade back toward the mid. Uses the L2 fields
// produced by the FIX depth path (#7); silent when depth is absent.
class MicropriceReversionStrategy final : public IStrategy {
public:
    MicropriceReversionStrategy(std::uint32_t venue, const char* symbol,
                                std::int64_t point_px,
                                std::int64_t min_div_points,
                                std::int64_t max_spread_points,
                                Lots lot_micro);
    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;
    double dev_metric() const override { return last_div_points_; }
    const char* symbol_name() const override { return symbol_; }

private:
    std::uint32_t venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  min_div_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;
    double        last_div_points_ = 0.0;
    std::optional<Signal> pending_;
};

// VWAP reversion: trades back to the size-weighted session running VWAP when
// the price stretches `band_points` away from it.
class VwapReversionStrategy final : public IStrategy {
public:
    VwapReversionStrategy(std::uint32_t venue, const char* symbol,
                          std::int64_t point_px, std::int64_t band_points,
                          std::int64_t max_spread_points, Lots lot_micro);
    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;
    double dev_metric() const override { return last_band_points_; }
    const char* symbol_name() const override { return symbol_; }

private:
    std::uint32_t venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  band_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;
    double        pv_ = 0.0;
    double        vol_ = 0.0;
    double        last_band_points_ = 0.0;
    std::optional<Signal> pending_;
};

} // namespace hft
