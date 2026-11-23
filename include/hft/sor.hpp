#pragma once
// Smart order router (roadmap #5/#15): venue selection and simple splitting.
//
// Inputs are executable top-of-book quotes per venue (fresh flag) plus
// per-venue execution statistics (fill ratio, reject ratio, RTT). Score:
//   buy  -> lower ask is better; sell -> higher bid is better
//   plus a latency penalty (RTT converted to points) and a health penalty
//   for venues with poor fill/reject ratios.
// The router returns up to two slices (60/40) when the runner-up is within
// `split_tolerance_points` of the best venue and the quantity allows it.
#include "types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <vector>

namespace hft {

struct VenueQuote {
    std::uint32_t venue_id = 0;
    Px            bid      = 0;
    Px            ask      = 0;
    Nanos         ts_ns    = 0;
    bool          fresh    = false;
};

struct VenueStats {
    double   fill_ratio  = 1.0; // fills / orders sent
    double   reject_ratio = 0.0;
    double   rtt_ns      = 0.0; // average report round-trip
    std::uint64_t orders = 0;
    std::uint64_t fills  = 0;
    std::uint64_t rejects = 0;
};

struct SorSlice {
    std::uint32_t venue_id = 0;
    Lots          lots     = 0;
};

struct SorConfig {
    Px     point_px = 1000;
    double latency_penalty_points = 0.0; // per second of RTT
    double health_penalty_points  = 0.0; // per 100% reject ratio
    Px     split_tolerance_points = 0;   // 0 = never split
    bool   split_enabled          = false;
};

class SmartOrderRouter {
public:
    explicit SmartOrderRouter(SorConfig cfg) : cfg_(cfg) {}

    void set_config(SorConfig cfg) { cfg_ = cfg; }

    // Returns an empty vector when no fresh two-sided quote exists.
    std::vector<SorSlice> route(Side side, Lots qty,
                                const std::vector<VenueQuote>& quotes,
                                const std::map<std::uint32_t, VenueStats>& stats) const {
        struct Scored {
            std::uint32_t venue;
            Px            px;
            double        score;
        };
        std::vector<Scored> scored;
        for (const auto& q : quotes) {
            if (!q.fresh) continue;
            if (!two_sided(q)) continue;
            const long double px = side == Side::Buy ? q.ask : q.bid;
            double penalty = 0.0;
            const auto it = stats.find(q.venue_id);
            if (it != stats.end()) {
                const double secs = it->second.rtt_ns / 1e9;
                penalty += secs * cfg_.latency_penalty_points *
                           static_cast<double>(cfg_.point_px);
                penalty += it->second.reject_ratio * cfg_.health_penalty_points *
                           static_cast<double>(cfg_.point_px);
            }
            // buy: lower ask better -> score positive for cheap venues
            const double score = side == Side::Buy
                                     ? -static_cast<double>(px) - penalty
                                     : static_cast<double>(px) - penalty;
            scored.push_back({q.venue_id, static_cast<Px>(px), score});
        }
        if (scored.empty()) return {};
        std::sort(scored.begin(), scored.end(),
                  [](const Scored& a, const Scored& b) { return a.score > b.score; });
        std::vector<SorSlice> out;
        if (!cfg_.split_enabled || qty < 2 || scored.size() < 2 ||
            cfg_.split_tolerance_points <= 0) {
            out.push_back({scored[0].venue, qty});
            return out;
        }
        const double diff = std::fabs(static_cast<double>(scored[0].px - scored[1].px));
        if (diff > static_cast<double>(cfg_.split_tolerance_points)) {
            out.push_back({scored[0].venue, qty});
            return out;
        }
        const Lots first = std::max<Lots>(1, (qty * 3) / 5); // 60/40 split
        const Lots second = qty - first;
        out.push_back({scored[0].venue, first});
        if (second > 0) out.push_back({scored[1].venue, second});
        return out;
    }

private:
    static bool two_sided(const VenueQuote& q) {
        return q.bid > 0 && q.ask > 0 && q.ask >= q.bid;
    }
    SorConfig cfg_;
};

} // namespace hft