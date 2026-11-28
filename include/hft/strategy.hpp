#pragma once
// Strategy engine interfaces + the MVP strategies:
//   MomentumArbitrageStrategy — 1LEG latency arbitrage (fast vs slow venue)
//   MeanReversionStrategy     — single-venue rolling-mean deviation
//   TwoLegSpreadStrategy      — 2LEG cross-broker spread (buy at the cheap leg)
// All price math is exact fixed-point (Px @ 1e-8, points = Px units).
#include "types.hpp"

#include <cstdint>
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
    Px   last_slow_ask() const noexcept { return have_slow_ ? slow_.ask : 0; }
    double dev_metric() const override { return last_gap_points_; }
    const char* symbol_name() const override { return symbol_; }

private:
    void evaluate();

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
    TwoLegSpreadStrategy(std::uint32_t venue_a,       // broker A (venue 2)
                         std::uint32_t venue_b,       // broker B (venue 3)
                         const char*   symbol,
                         std::int64_t  point_px,
                         std::int64_t  min_gap_points,    // InpSelisih (0.80 -> pts)
                         std::int64_t  max_spread_points, // both legs
                         Lots          lot_micro);

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    double        last_gap_points() const noexcept { return last_gap_points_; }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }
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

    // Hedge-pair lifecycle (called by main once the pair is live / closed).
    void begin_pair() { pair_open_ = true; }
    // R-01: restore a pair journaled before a restart, including its locked
    // entry gap so the combined exit remains correct.
    void begin_pair(int kind, Px entry_gap) noexcept {
        pair_kind_      = kind;
        pair_entry_gap_ = entry_gap;
        pair_open_      = true;
    }
    void end_pair() { pair_open_ = false; }
    int pair_kind() const noexcept { return pair_kind_; }
    Px  pair_entry_gap() const noexcept { return pair_entry_gap_; }
    bool pair_open() const noexcept { return pair_open_; }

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

    // hedge pair state (armed at signal emission, frozen by begin_pair)
    bool        pair_open_       = false;
    int         pair_kind_       = 0; // 0 = A cheap (buy A/sell B), 1 = B cheap
    Px          pair_entry_gap_  = 0; // locked entry gap in Px
    bool        use_microprice_ = false;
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
