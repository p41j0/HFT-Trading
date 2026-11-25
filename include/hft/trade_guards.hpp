#pragma once
// Trade-quality guards ("own trades" mode, Westernpips-style):
//   ExecutionGuard - pauses NEW entries when fills come back slower than a
//                    threshold too often (broker A/B book, plugin, bridge lag).
//   SlippageGuard  - pauses NEW entries when realized adverse slippage on this
//                    account exceeds a points budget too often (last look,
//                    asymmetric markups, requote storms).
//
// Both are state machines with two counters:
//   total_above_  - slow/over-budget fills during this run (never reset by a
//                    good fill; a full pause needs an explicit reset/restart)
//   consecutive_  - slow/over-budget fills in a row (a good fill resets it)
// A guard blocks when either configured limit is reached, and stays blocked
// until reset() (the engine restart path) - matching WP7 own-trades mode.
//
// Exits are never blocked by these guards: the engine keeps closing open risk.
#include <cstdint>

namespace hft {

struct ExecutionGuardConfig {
    bool   enabled        = false;
    double threshold_ms   = 0.0;  // fill latency at/above this counts
    int    max_total      = 0;    // 0 = counter disabled
    int    max_consecutive = 0;   // 0 = counter disabled
};

class ExecutionGuard final {
public:
    ExecutionGuard() = default;
    explicit ExecutionGuard(const ExecutionGuardConfig& cfg) : cfg_(cfg) {}

    void configure(const ExecutionGuardConfig& cfg) noexcept {
        cfg_ = cfg;
        reset();
    }

    // Feed one realized execution latency (send -> fill report).
    // Returns true exactly once: on the observation that trips the guard.
    bool observe(double exec_ms) noexcept {
        if (!cfg_.enabled || cfg_.threshold_ms <= 0.0) return false;
        if (blocked_) return false;
        if (exec_ms >= cfg_.threshold_ms) {
            ++total_;
            ++consecutive_;
            if (cfg_.max_total > 0 && total_ >= cfg_.max_total) return trip();
            if (cfg_.max_consecutive > 0 && consecutive_ >= cfg_.max_consecutive)
                return trip();
        } else {
            consecutive_ = 0;
        }
        return false;
    }

    void reset() noexcept { total_ = 0; consecutive_ = 0; blocked_ = false; }

    bool blocked() const noexcept { return blocked_; }
    int  total_above() const noexcept { return total_; }
    int  consecutive_above() const noexcept { return consecutive_; }

private:
    bool trip() noexcept {
        blocked_ = true;
        return true;
    }

    ExecutionGuardConfig cfg_{};
    int  total_       = 0;
    int  consecutive_ = 0;
    bool blocked_     = false;
};

struct SlippageGuardConfig {
    bool   enabled        = false;
    double max_points     = 0.0;  // adverse points beyond this counts
    int    max_total      = 0;
    int    max_consecutive = 0;
};

class SlippageGuard final {
public:
    SlippageGuard() = default;
    explicit SlippageGuard(const SlippageGuardConfig& cfg) : cfg_(cfg) {}

    void configure(const SlippageGuardConfig& cfg) noexcept {
        cfg_ = cfg;
        reset();
    }

    // adverse_pts: positive = fill worse than the reference price (points).
    // Returns true exactly once: on the observation that trips the guard.
    bool observe(double adverse_pts) noexcept {
        if (!cfg_.enabled || cfg_.max_points <= 0.0) return false;
        if (blocked_) return false;
        if (adverse_pts > cfg_.max_points) {
            ++total_;
            ++consecutive_;
            if (cfg_.max_total > 0 && total_ >= cfg_.max_total) return trip();
            if (cfg_.max_consecutive > 0 && consecutive_ >= cfg_.max_consecutive)
                return trip();
        } else {
            consecutive_ = 0;
        }
        return false;
    }

    void reset() noexcept { total_ = 0; consecutive_ = 0; blocked_ = false; }

    bool blocked() const noexcept { return blocked_; }
    int  total_above() const noexcept { return total_; }
    int  consecutive_above() const noexcept { return consecutive_; }

private:
    bool trip() noexcept {
        blocked_ = true;
        return true;
    }

    SlippageGuardConfig cfg_{};
    int  total_       = 0;
    int  consecutive_ = 0;
    bool blocked_     = false;
};

} // namespace hft
