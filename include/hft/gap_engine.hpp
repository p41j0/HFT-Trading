#pragma once
// S4: cost-aware gap engine (WP7 Gap Engine remainder).
//
// The momentum strategy already prices the slow spread + commission into its
// entry threshold. This component adds the WP7 feed-normalisation and
// signal-quality filters around that threshold:
//
//   AutoShift   - manual ShiftBid/ShiftAsk, or an automatic offset estimate
//                 from a Ticks / Time / Both window using the Median or the
//                 per-side BidAsk method. WaitingToBeFilled keeps entries
//                 paused until the window is full.
//   AvgSpread   - rolling average spread per role plus current/average
//                 filters for fast and slow, on entry and on exit.
//   FastCoef    - MinFastCoef / FastCoefPeriod: how much of the observed gap
//                 movement was produced by the fast feed (0..1).
//   MinGapFast  - minimum fast-side move over the last GapFastTicks ticks,
//                 so a slow-side wobble cannot fake directional momentum.
//   Minimum TPS - reference ticks/second over a window; quiet feeds pause.
//   GapConfirm  - the tradable gap must stay above the threshold for
//                 period_ms before it is tradable.
//   SlowJump    - an abnormal slow-quote jump pauses entries for a cooldown.
//   Bad data    - 3 (configurable) consecutive structurally invalid quotes
//                 from a venue block it until 3 good quotes arrive.
//   Freeze      - a silent feed beyond freeze_ms pauses entries.
//
// Every limit is 0/off by default and the defaults reproduce the pre-S4
// behaviour (threshold = min gap + slow spread + commission).
#include "hft/types.hpp"

#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace hft {

struct GapEngineConfig {
    enum class AutoShiftMode : std::uint8_t {
        Off   = 0,
        Ticks = 1,
        Time  = 2,
        Both  = 3,
    };
    enum class ShiftMethod : std::uint8_t {
        Median = 0,
        BidAsk = 1,
    };

    // --- AutoShift ---------------------------------------------------------
    AutoShiftMode auto_shift        = AutoShiftMode::Off;
    ShiftMethod   auto_shift_method = ShiftMethod::Median;
    int           auto_shift_ticks = 100;   // Ticks window (samples)
    int           auto_shift_ms    = 5000;  // Time window (ms)
    bool          shift_wait_filled = true; // WaitingToBeFilled
    // Manual shift, points. Positive means "fast is quoted this many points
    // above slow" and is therefore subtracted from the fast quote. Also used
    // as an extra bias when AutoShift is on.
    double        shift_bid_points = 0.0;   // ShiftBid
    double        shift_ask_points = 0.0;   // ShiftAsk

    // --- AvgSpread / spread filters ---------------------------------------
    int    avg_spread_ticks            = 100;
    double max_fast_spread_points      = 0.0; // entry, 0 = off
    double max_slow_spread_points      = 0.0; // entry, 0 = off
    double max_avg_fast_spread_points  = 0.0; // entry, 0 = off
    double max_avg_slow_spread_points  = 0.0; // entry, 0 = off
    double exit_max_fast_spread_points = 0.0; // exit, 0 = off
    double exit_max_slow_spread_points = 0.0; // exit, 0 = off
    double exit_max_avg_fast_spread_points = 0.0; // exit, 0 = off
    double exit_max_avg_slow_spread_points = 0.0; // exit, 0 = off

    // --- Spread-spike guard (ADAPTIVE, scale-free) -------------------------
    // Block when the live spread spikes to >= ratio * its rolling average
    // (news/open). A ratio is dimensionless, so ONE default works across
    // EURUSD (~1pt), XAUUSD (~20pt), BTCUSD, etc. — unlike the absolute
    // max_*_points above, which would need a different number per symbol.
    // 0 = off. Entry defaults block at 3x; exit at 5x (never trap a position).
    double max_fast_spread_ratio      = 3.0; // entry, 0 = off
    double max_slow_spread_ratio      = 3.0; // entry, 0 = off
    double exit_max_fast_spread_ratio = 5.0; // exit, 0 = off
    double exit_max_slow_spread_ratio = 5.0; // exit, 0 = off

    // --- FastCoef / MinGapFast ---------------------------------------------
    int    fast_coef_period    = 50;  // FastCoefPeriod, paired samples
    double min_fast_coef       = 0.0; // MinFastCoef, 0 = off
    double min_gap_fast_points = 0.0; // MinGapFast, 0 = off
    int    gap_fast_ticks      = 3;   // GapFastTicks

    // --- TPS ---------------------------------------------------------------
    double min_tps       = 0.0;  // Minimum TPS, 0 = off
    int    tps_window_ms = 1000;

    // --- GapConfirmation ---------------------------------------------------
    int    gap_confirm_ms     = 0;   // 0 = off
    double gap_confirm_points = 0.0; // 0 => entry threshold is used

    // --- SlowJumpFilter ----------------------------------------------------
    double slow_jump_points      = 0.0; // 0 = off, points
    int    slow_jump_ms          = 100;   // window between consecutive ticks
    int    slow_jump_cooldown_ms = 1000; // pause after a detected jump

    // --- bad data ----------------------------------------------------------
    int    bad_data_limit             = 3;  // 0 = off (legacy feed truth)
    double bad_data_max_spread_points = 0.0; // 0 => structural checks only

    // --- freeze ------------------------------------------------------------
    int    freeze_ms = 0; // 0 = off (global stale_limit_sec still applies)

    bool filter_active() const noexcept {
        return auto_shift != AutoShiftMode::Off ||
               shift_bid_points != 0.0 || shift_ask_points != 0.0 ||
               max_fast_spread_points > 0.0 ||
               max_slow_spread_points > 0.0 ||
               max_avg_fast_spread_points > 0.0 ||
               max_avg_slow_spread_points > 0.0 ||
               max_fast_spread_ratio > 0.0 ||
               max_slow_spread_ratio > 0.0 ||
               min_fast_coef > 0.0 ||
               min_gap_fast_points > 0.0 ||
               min_tps > 0.0 ||
               gap_confirm_ms > 0 ||
               slow_jump_points > 0.0 ||
               freeze_ms > 0 ||
               bad_data_limit > 0;
    }
};

enum class GapBlock : std::uint8_t {
    None = 0,
    NoQuotes,
    BadFast,
    BadSlow,
    FrozenFast,
    FrozenSlow,
    FastSpread,
    SlowSpread,
    AvgFastSpread,
    AvgSlowSpread,
    FastCoefWaiting,
    FastCoef,
    GapFastWaiting,
    GapFast,
    Tps,
    SlowJump,
    ShiftWaiting,
    Confirm,
};

const char* gap_block_name(GapBlock block) noexcept;

struct GapEval {
    std::int64_t buy_gap_px   = 0;
    std::int64_t sell_gap_px  = 0;
    std::int64_t threshold_px = 0;
    std::int64_t shift_bid_px = 0;
    std::int64_t shift_ask_px = 0;
    double buy_gap_points     = 0.0;
    double sell_gap_points    = 0.0;
    double threshold_points   = 0.0;
    double fast_spread_points = 0.0;
    double slow_spread_points = 0.0;
    double avg_fast_spread_points = 0.0;
    double avg_slow_spread_points = 0.0;
    double fast_coef          = 0.0;
    double tps                = 0.0;
    GapBlock block            = GapBlock::None;
    bool   buy_ok             = false;
    bool   sell_ok            = false;
};

// Venue-side stateful filter book. One instance per momentum engine.
class GapEngine {
public:
    void configure(const GapEngineConfig& config);
    const GapEngineConfig& config() const noexcept { return config_; }
    void reset();

    // Validate a quote and update the role's history/liveness. Returns false
    // when the quote must not replace the strategy's current reference.
    bool accept_fast(const TickData& tick, Nanos now,
                     std::int64_t point_px);
    bool accept_slow(const TickData& tick, Nanos now,
                     std::int64_t point_px);

    // Feed the latest accepted pair; drives AutoShift / FastCoef samples.
    void sample_shift(const TickData& fast, const TickData& slow, Nanos now);

    GapEval evaluate(const TickData& fast, const TickData& slow,
                     std::int64_t point_px, std::int64_t min_gap_points,
                     double commission_points, int signal_mode,
                     bool use_microprice, Nanos now);

    // Exit-side spread filter only (bad data/freeze must never trap a
    // position; the caller can still flatten manually or by TP/SL).
    bool exit_allowed(const TickData& fast, const TickData& slow,
                      std::int64_t point_px) const noexcept;

    double avg_fast_spread_points(std::int64_t point_px) const noexcept;
    double avg_slow_spread_points(std::int64_t point_px) const noexcept;
    double fast_coef() const noexcept { return last_fast_coef_; }
    double tps(Nanos now) const noexcept;
    std::int64_t shift_bid_px() const noexcept { return shift_bid_px_; }
    std::int64_t shift_ask_px() const noexcept { return shift_ask_px_; }
    GapBlock last_block() const noexcept { return last_block_; }
    bool fast_blocked() const noexcept { return fast_blocked_; }
    bool slow_blocked() const noexcept { return slow_blocked_; }
    int  consecutive_bad_fast() const noexcept { return bad_fast_; }
    int  consecutive_bad_slow() const noexcept { return bad_slow_; }

private:
    struct PairSample {
        Nanos ts       = 0;
        Px    fast_bid = 0;
        Px    fast_ask = 0;
        Px    slow_bid = 0;
        Px    slow_ask = 0;
    };
    struct SpreadWindow {
        std::deque<Px> values;
        Px             sum = 0;
        void           push(Px v, int cap);
        double         avg_points(std::int64_t point_px) const noexcept;
    };

    bool valid_quote(const TickData& tick) const noexcept;
    bool quote_bad(const TickData& tick, std::int64_t point_px) const noexcept;
    bool frozen_fast(Nanos now) const noexcept;
    bool frozen_slow(Nanos now) const noexcept;
    void prune_tps(Nanos now);
    void prune_shift(Nanos now);
    void update_shift(Nanos now);
    bool coef_ready() const noexcept;
    void prune_coef();

    GapEngineConfig config_{};

    // AutoShift sample buffers
    std::deque<PairSample> shift_samples_;
    std::int64_t           auto_shift_bid_px_ = 0;
    std::int64_t           auto_shift_ask_px_ = 0;
    std::int64_t           shift_bid_px_ = 0;
    std::int64_t           shift_ask_px_ = 0;
    bool                   shift_ready_  = false;
    bool                   suppress_next_shift_sample_ = false;

    // FastCoef paired history (only the tail matters)
    std::deque<PairSample> coef_samples_;
    double                 last_fast_coef_ = 0.0;

    // Fast mid history for MinGapFast (independent of slow liveness)
    std::deque<std::pair<Nanos, Px>> fast_mids_;

    // Average spreads
    SpreadWindow fast_spread_;
    SpreadWindow slow_spread_;

    // TPS
    std::deque<Nanos> fast_ticks_;

    // liveness / bad data
    Nanos last_fast_ns_ = 0;
    Nanos last_slow_ns_ = 0;
    int   bad_fast_     = 0;
    int   bad_slow_     = 0;
    int   good_fast_    = 0;
    int   good_slow_    = 0;
    bool  fast_blocked_ = false;
    bool  slow_blocked_ = false;

    // SlowJump cooldown
    Px    last_slow_mid_      = 0;
    Nanos last_slow_mid_ns_   = 0;
    Nanos slow_jump_until_ns_ = 0;

    // confirmation latches
    Nanos confirm_buy_since_ns_  = 0;
    Nanos confirm_sell_since_ns_ = 0;

    GapBlock last_block_ = GapBlock::None;
};

// Load gap_* keys from the flat JSON text. prefix is "" for process defaults
// or "<SYMBOL>." for per-symbol overrides. Values missing at the prefixed key
// fall back to the global key, then to `base`. On a malformed value `error`
// receives a human-readable reason and false is returned.
bool load_gap_engine_config(const std::string& raw,
                            const std::string& prefix,
                            const GapEngineConfig& base,
                            GapEngineConfig& out,
                            std::string* error);

} // namespace hft
