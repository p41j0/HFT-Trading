#pragma once
// WP7 S12 volume management: one lot calculation shared by every entry path.
//
// Modes (highest priority first):
//   risk_pct > 0        lot = equity * risk_pct/100 / (stop_points * value_per_point_lot)
//   equity_divider > 0  lot = equity / equity_divider
//   otherwise           fixed_lots (the historical "lot" config)
//
// The result is rounded DOWN to the broker lot step, then clamped to the
// broker MinVolume/MaxVolume. Rounding down keeps a risk-percent trade at or
// below the requested risk. MinLot/LotStep (WP7 names) map to min_lots and
// lot_step here. Split volume implements NTrades: one signal may be sent as N
// parallel orders whose sum is exactly the sized volume.
#include "types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace hft {

struct VolumeSpec {
    double fixed_lots       = 0.01;
    double risk_pct         = 0.0;  // 0 = off
    double equity           = 0.0;  // account equity at decision time
    double stop_points      = 0.0;  // SL distance used by risk_pct
    double point_value_lot  = 0.0;  // account ccy per point per lot
    double equity_divider   = 0.0;  // 0 = off
    double min_lots         = 0.01;
    double max_lots         = 100.0;
    double lot_step         = 0.01;
};

inline Lots volume_step_micro(const VolumeSpec& s) {
    const double step = s.lot_step > 0.0 ? s.lot_step : 0.01;
    const auto v = static_cast<std::int64_t>(
        std::llround(step * static_cast<double>(LOT_SCALE)));
    return v >= 1 ? v : 1;
}

inline Lots volume_min_micro(const VolumeSpec& s, Lots step) {
    const double mn = s.min_lots > 0.0 ? s.min_lots : 0.01;
    auto v = static_cast<std::int64_t>(
        std::llround(mn * static_cast<double>(LOT_SCALE)));
    if (v < step) v = step;
    // MinLot must itself sit on the lot grid.
    v = ((v + step - 1) / step) * step;
    return v;
}

inline Lots volume_max_micro(const VolumeSpec& s, Lots step) {
    const double mx = s.max_lots > 0.0 ? s.max_lots : 100.0;
    auto v = static_cast<std::int64_t>(
        std::llround(mx * static_cast<double>(LOT_SCALE)));
    if (v < step) v = step;
    v = (v / step) * step;
    return v;
}

// Convert a lots amount to micro-lots on the broker grid. Floors (never
// exceeds the requested size) and clamps into [MinVolume, MaxVolume].
inline Lots volume_from_lots(double lots, const VolumeSpec& s) {
    const Lots step = volume_step_micro(s);
    const Lots mn   = volume_min_micro(s, step);
    Lots mx         = volume_max_micro(s, step);
    if (mx < mn) mx = mn;

    Lots micro = 0;
    if (std::isfinite(lots) && lots > 0.0)
        micro = static_cast<Lots>(std::floor(
            lots * static_cast<double>(LOT_SCALE) + 1e-9));
    micro = (micro / step) * step; // round down to lot step
    if (micro < mn) micro = mn;
    if (micro > mx) micro = mx;
    return micro;
}

// Size one entry from the configured mode. Returns micro-lots.
inline Lots size_volume(const VolumeSpec& s) {
    if (s.risk_pct > 0.0 && s.equity > 0.0 && s.stop_points > 0.0 &&
        s.point_value_lot > 0.0) {
        const double risk_money = s.equity * (s.risk_pct / 100.0);
        const double lot = risk_money /
                           (s.stop_points * s.point_value_lot);
        return volume_from_lots(lot, s);
    }
    if (s.equity_divider > 0.0 && s.equity > 0.0)
        return volume_from_lots(s.equity / s.equity_divider, s);
    if (s.risk_pct > 0.0 || s.equity_divider > 0.0)
        return volume_from_lots(0.0, s); // no equity feed -> smallest valid
    return volume_from_lots(s.fixed_lots, s);
}

// NTrades: divide one sized order into n parallel children on the lot grid.
// When total is too small to support n pieces of min_lots the count is reduced.
inline std::vector<Lots> split_volume(Lots total_micro, int ntrades,
                                    Lots lot_step, Lots min_micro) {
    if (lot_step < 1) lot_step = 1;
    if (min_micro < lot_step) min_micro = lot_step;
    std::vector<Lots> out;
    if (total_micro <= 0) return out;
    if (ntrades <= 1 || total_micro < min_micro * 2) {
        out.push_back(total_micro);
        return out;
    }
    int n = ntrades;
    const Lots max_parts = total_micro / min_micro;
    if (max_parts < n) n = static_cast<int>(max_parts);
    if (n < 1) n = 1;
    Lots per = (total_micro / n) / lot_step * lot_step;
    if (per < min_micro) per = min_micro;
    if (per * n > total_micro) per = (total_micro / n) / lot_step * lot_step;
    if (per <= 0) {
        out.push_back(total_micro);
        return out;
    }
    for (int i = 0; i + 1 < n; ++i) out.push_back(per);
    out.push_back(total_micro - per * static_cast<Lots>(n - 1));
    return out;
}

} // namespace hft
