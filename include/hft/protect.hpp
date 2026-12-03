#pragma once
// S8 broker-side protective bracket helpers.
//
// The engine's own TP/SL stays the fast exit; the broker level is the disaster
// bracket. Two details decide whether the bracket behaves correctly:
//
//   1. A terminal clamps SL/TP to its stops level, so the level actually live
//      can differ from the level requested. Only the PROTECTED answer is truth;
//      adopting the request made the next pass compare against a level that was
//      never placed and re-send it forever.
//   2. Breakeven/trailing may only ever improve a level, and only by at least
//      the configured step, or a moving market produces a PROTECT flood.

#include "types.hpp"

namespace hft {

// Which side of the book the position sits on (mirrors Side but kept local so
// this header stays dependency-free for tests).
enum class ProtectSide : std::uint8_t { Buy = 0, Sell = 1 };

// Merge a PROTECTED answer into the tracked bracket. A side reported as 0 was
// not part of this request, so it keeps its previous value.
struct ProtectLevels {
    Px sl_px = 0;
    Px tp_px = 0;

    // Returns true when the broker reported a level different from the one the
    // engine had recorded (a clamp or a terminal-side adjustment).
    bool apply_broker(Px broker_sl, Px broker_tp) noexcept {
        bool changed = false;
        if (broker_sl > 0 && broker_sl != sl_px) {
            sl_px   = broker_sl;
            changed = true;
        }
        if (broker_tp > 0 && broker_tp != tp_px) {
            tp_px   = broker_tp;
            changed = true;
        }
        return changed;
    }
};

// Would moving the stop from `current_sl` to `new_sl` tighten protection?
// BUY: a higher stop is tighter. SELL: a lower stop is tighter. `step` is the
// minimum improvement; 0 accepts any improvement. A zero current stop means
// "no bracket yet" and any valid new stop wins.
inline bool protect_sl_improves(ProtectSide side, Px current_sl, Px new_sl,
                                Px step) noexcept {
    if (new_sl <= 0) return false;
    if (side == ProtectSide::Buy) {
        if (current_sl <= 0) return true;
        if (new_sl <= current_sl) return false;
        return step <= 0 || new_sl >= current_sl + step;
    }
    if (current_sl <= 0) return true;
    if (new_sl >= current_sl) return false;
    return step <= 0 || new_sl + step <= current_sl;
}

// Should the engine send a PROTECT for `new_sl`?
//
// Improving the level is not enough: a terminal clamps SL/TP to its stops
// level, so a request above what the broker accepts comes back unchanged. The
// next pass recomputes the same `new_sl`, sees it still better than the clamped
// live level, and re-sends it — forever, once per throttle window. Comparing
// against the last REQUESTED level stops that loop while still letting the
// bracket advance as soon as the market moves far enough to change new_sl.
inline bool protect_needs_request(ProtectSide side, Px current_sl,
                                  Px last_request_sl, Px new_sl,
                                  Px step) noexcept {
    if (!protect_sl_improves(side, current_sl, new_sl, step)) return false;
    if (last_request_sl > 0 && new_sl == last_request_sl) return false;
    return true;
}

// Breakeven: once the position is `be_off` in profit, never let the stop sit
// worse than entry. Returns the candidate stop (unchanged when not yet earned).
inline Px protect_breakeven_sl(ProtectSide side, Px entry_px, Px best_px,
                               Px current_sl, Px be_off) noexcept {
    if (be_off <= 0 || entry_px <= 0 || best_px <= 0) return current_sl;
    if (side == ProtectSide::Buy) {
        if (best_px - entry_px < be_off) return current_sl;
        return entry_px > current_sl ? entry_px : current_sl;
    }
    if (entry_px - best_px < be_off) return current_sl;
    return current_sl == 0 || entry_px < current_sl ? entry_px : current_sl;
}

// Trailing: keep the stop `tr_off` behind the best favourable price.
inline Px protect_trailing_sl(ProtectSide side, Px entry_px, Px best_px,
                              Px current_sl, Px tr_off) noexcept {
    if (tr_off <= 0 || entry_px <= 0 || best_px <= 0) return current_sl;
    if (side == ProtectSide::Buy) {
        if (best_px - entry_px < tr_off) return current_sl;
        const Px trail = best_px - tr_off;
        return trail > current_sl ? trail : current_sl;
    }
    if (entry_px - best_px < tr_off) return current_sl;
    const Px trail = best_px + tr_off;
    return current_sl == 0 || trail < current_sl ? trail : current_sl;
}

} // namespace hft
