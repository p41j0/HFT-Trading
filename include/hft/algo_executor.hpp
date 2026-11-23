#pragma once
// TWAP / VWAP execution planners (roadmap #13). The venue-side order types
// (limit/stop/post-only) are executed through the EA wire; these algos split
// a total volume into child market slices spaced over time.
#include "types.hpp"

#include <cstdint>
#include <vector>

namespace hft {

enum class AlgoKind : std::uint8_t { Twap = 0, Vwap = 1 };

struct AlgoSlice {
    std::uint32_t delay_ms = 0; // relative to plan start
    Lots          lots     = 0;
};

// Plan `total` micro-lots over `slices` child orders every `interval_ms`.
// TWAP: equal weights. VWAP: triangular volume profile (ramp up/down).
// Sum(lots) == total exactly; the remainder goes to the earliest slices.
inline std::vector<AlgoSlice> plan_algo(AlgoKind kind, Lots total,
                                        int slices, int interval_ms) {
    std::vector<AlgoSlice> out;
    if (total <= 0 || slices <= 0 || interval_ms < 0) return out;
    std::vector<Lots> w(static_cast<std::size_t>(slices), 1);
    if (kind == AlgoKind::Vwap) {
        for (int i = 0; i < slices; ++i) {
            const int left  = i + 1;
            const int right = slices - i;
            w[static_cast<std::size_t>(i)] = left < right ? left : right;
        }
    }
    Lots wsum = 0;
    for (Lots x : w) wsum += x;
    Lots assigned = 0;
    for (int i = 0; i < slices; ++i) {
        Lots lots = static_cast<Lots>(
            static_cast<double>(total) * static_cast<double>(w[static_cast<std::size_t>(i)]) /
            static_cast<double>(wsum));
        if (lots == 0) lots = 1; // never emit a zero child
        assigned += lots;
        out.push_back({static_cast<std::uint32_t>(interval_ms) *
                           static_cast<std::uint32_t>(i),
                       lots});
    }
    // adjust down/up to the exact total
    while (assigned > total) {
        for (auto it = out.rbegin(); it != out.rend() && assigned > total; ++it) {
            if (it->lots > 1) {
                --it->lots;
                --assigned;
            }
        }
        if (assigned > total && out.empty()) break;
        if (assigned > total) {
            // every slice is 1 but total smaller than slices: drop tail slices
            if (out.size() > static_cast<std::size_t>(total)) {
                out.resize(static_cast<std::size_t>(total));
                assigned = total;
            } else {
                break;
            }
        }
    }
    std::size_t i = 0;
    while (assigned < total) {
        out[i % out.size()].lots++;
        ++assigned;
        ++i;
    }
    return out;
}

inline const char* algo_kind_name(AlgoKind k) {
    return k == AlgoKind::Twap ? "twap" : "vwap";
}

} // namespace hft