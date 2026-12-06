#pragma once
// Position holding-time policy: MinOrderTime + Randomized Closure.
// Applied once per entry fill; the engine stores the resulting deadline and
// refuses to send any exit for that position before it passes (manual close button
// included, matching the WP7 MinOrderTime semantics).
//
//   delay = min_hold_ms + uniform(jitter_from_ms, jitter_to_ms)
//
// A randomized extra delay makes holding times non-constant, which is what
// broker risk systems look at first when they hunt latency-arbitrage flow.
// Negative values are clamped to zero; from > to is swapped.
#include <cstdint>
#include <random>
#include <utility>

namespace hft {

struct HoldPolicy {
    std::int64_t min_hold_ms   = 0;
    std::int64_t jitter_from_ms = 0;
    std::int64_t jitter_to_ms   = 0;

    bool active() const noexcept {
        return min_hold_ms > 0 || jitter_to_ms > 0 || jitter_from_ms > 0;
    }
};

inline std::int64_t sample_hold_delay_ms(const HoldPolicy& p,
                                         std::mt19937_64& rng) noexcept {
    std::int64_t lo = p.jitter_from_ms;
    std::int64_t hi = p.jitter_to_ms;
    if (lo < 0) lo = 0;
    if (hi < 0) hi = 0;
    if (hi < lo) std::swap(lo, hi);
    std::int64_t delay = p.min_hold_ms > 0 ? p.min_hold_ms : 0;
    if (hi > 0) {
        std::uniform_int_distribution<std::int64_t> dist(lo, hi);
        delay += dist(rng);
    }
    return delay;
}

// A1: decide whether an exit may be sent now given the position deadline.
// A stop-loss bypasses MinOrderTime / randomized closure when protect_sl is on;
// take-profit / gap closes still wait for the deadline. `is_sl_exit` marks the
// decision as stop-loss-driven. The deadline 0 means "no active hold".
inline bool exit_gate_open(std::int64_t now_ns, std::int64_t hold_until_ns,
                           bool is_sl_exit, bool protect_sl_from_hold) noexcept {
    if (protect_sl_from_hold && is_sl_exit) return true;
    return hold_until_ns == 0 || now_ns >= hold_until_ns;
}

// A3: pick the TP/SL anchor price. When anchor == signal and a signal price is
// known, measure from the signal reference so slippage does not shift the
// target; otherwise measure from the actual entry fill.
inline std::int64_t tp_sl_anchor_px(std::int64_t entry_px,
                                    std::int64_t signal_px,
                                    bool anchor_signal) noexcept {
    return (anchor_signal && signal_px > 0) ? signal_px : entry_px;
}

} // namespace hft
