#pragma once
// Strategy engine interfaces + the two MVP strategies:
//   MomentumArbitrageStrategy — 1LEG latency arbitrage (fast vs slow venue)
//   MeanReversionStrategy     — single-venue rolling-mean deviation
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

// One-leg momentum arbitrage: when the fast (leading) venue's mid diverges
// from the slow (lagging) venue's mid by >= min_gap points (EXACT integer
// math in Px units), expect the slow venue to catch up and trade in the
// direction of the fast move. Parameters mirror westernpips main.xml:
// MinimumLevel, MaxSpread, Point, Lot.
class MomentumArbitrageStrategy final : public IStrategy {
public:
    MomentumArbitrageStrategy(std::uint32_t fast_venue,
                              std::uint32_t slow_venue,
                              const char*   symbol,
                              std::int64_t  point_px,           // 0.00001 -> 1000
                              std::int64_t  min_gap_points,     // MinimumLevel (25)
                              std::int64_t  max_spread_points,  // MaxSpread (20)
                              Lots          lot_micro);         // main.xml Lot (0.01 -> 1)

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    // Exposed for tests / dashboards.
    double last_gap_points() const noexcept { return last_gap_points_; }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }
    Px   last_fast_bid() const noexcept { return have_fast_ ? fast_.bid : 0; }
    Px   last_slow_bid() const noexcept { return have_slow_ ? slow_.bid : 0; }
    double dev_metric() const override { return last_gap_points_; }
    const char* symbol_name() const override { return symbol_; }

private:
    void evaluate();

    std::uint32_t fast_venue_;
    std::uint32_t slow_venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    std::int64_t  min_gap_points_;
    std::int64_t  max_spread_points_;
    Lots          lot_micro_;

    bool     have_fast_ = false;
    bool     have_slow_ = false;
    TickData fast_{};
    TickData slow_{};

    double                last_gap_points_ = 0.0; // display-only
    std::uint64_t         ticks_seen_      = 0;
    std::optional<Signal> pending_;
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
};

} // namespace hft
