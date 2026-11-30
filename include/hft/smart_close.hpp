#pragma once
// S10 Smart Close: decide whether entry slippage consumed the signal edge and
// how the surviving exit targets move so that slippage is not paid twice.
//
// The engine calls this after an entry fill. A single-leg engine sums its own
// adverse slippage; a twoleg pair sums both legs and uses the larger edge.
// `smart_close_slippage_pct` is the share of that edge at which the position
// (or the whole pair) is closed immediately.
#include <cstdint>

namespace hft {

struct SmartCloseInput {
    bool          enabled = false;
    bool          hidden = false;
    bool          fired = false;
    bool          has_position = false;
    bool          twoleg = false;
    bool          pair_ready = false; // twin locked and still open
    double        slippage_pct = 80.0;
    std::int64_t  edge_pts = 0;
    std::int64_t  slip_pts = 0;
    std::int64_t  twin_edge_pts = 0;
    std::int64_t  twin_slip_pts = 0;
};

struct SmartCloseDecision {
    bool         fire = false;
    std::int64_t edge_pts = 0;
    std::int64_t slip_pts = 0;
    std::int64_t exit_slip_pts = 0;
};

inline SmartCloseDecision decide_smart_close(
    const SmartCloseInput& in, bool adjust_tpsl) noexcept {
    SmartCloseDecision out{};
    if (!in.enabled || in.hidden || in.fired || !in.has_position ||
        in.edge_pts <= 0)
        return out;
    if (in.twoleg && !in.pair_ready) return out;

    std::int64_t edge = in.edge_pts;
    std::int64_t slip = in.slip_pts;
    if (in.twoleg) {
        slip += in.twin_slip_pts;
        if (in.twin_edge_pts > edge) edge = in.twin_edge_pts;
    }
    const double trigger =
        in.slippage_pct * 0.01 * static_cast<double>(edge);
    if (static_cast<double>(slip) < trigger) return out;

    out.fire = true;
    out.edge_pts = edge;
    out.slip_pts = slip;
    out.exit_slip_pts = adjust_tpsl ? slip : 0;
    return out;
}

// Exit levels measured from the fill: the entry slippage is not paid twice.
inline std::int64_t smart_close_tp_pts(
    std::int64_t tp_pts, std::int64_t exit_slip_pts) noexcept {
    if (exit_slip_pts <= 0) return tp_pts;
    const std::int64_t adjusted = tp_pts - exit_slip_pts;
    return adjusted < 1 ? 1 : adjusted;
}

inline std::int64_t smart_close_sl_pts(
    std::int64_t sl_pts, std::int64_t exit_slip_pts) noexcept {
    return exit_slip_pts > 0 ? sl_pts + exit_slip_pts : sl_pts;
}

inline std::int64_t smart_close_target_pts(
    std::int64_t target_pts, std::int64_t exit_slip_pts) noexcept {
    return exit_slip_pts > 0 ? target_pts + exit_slip_pts : target_pts;
}

} // namespace hft
