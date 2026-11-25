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

} // namespace hft
