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
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <system_error>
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

// --- R-10: venue score persistence -------------------------------------------
// Scores are advisory (never risk-critical), but resetting them to neutral on
// every restart hides a chronically slow or rejecting venue for a while.
// Format: JSON Lines, one object per venue. Torn/unknown lines are ignored.
inline bool venue_json_num(const std::string& line, const char* key, double* out) {
    const std::string k = std::string("\"") + key + "\":";
    const std::size_t p = line.find(k);
    if (p == std::string::npos || out == nullptr) return false;
    const char* first = line.c_str() + p + k.size();
    char* end = nullptr;
    const double v = std::strtod(first, &end);
    if (end == first) return false;
    *out = v;
    return true;
}

inline bool save_venue_stats(
    const std::string& path,
    const std::map<std::uint32_t, VenueStats>& stats) {
    if (path.empty()) return false;
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, ec);
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    f.precision(17);
    for (const auto& [venue, s] : stats) {
        f << "{\"venue\":" << venue
          << ",\"orders\":" << s.orders
          << ",\"fills\":" << s.fills
          << ",\"rejects\":" << s.rejects
          << ",\"fill_ratio\":" << s.fill_ratio
          << ",\"reject_ratio\":" << s.reject_ratio
          << ",\"rtt_ns\":" << s.rtt_ns << "}\n";
    }
    f.flush();
    return static_cast<bool>(f);
}

inline bool load_venue_stats(
    const std::string& path,
    std::map<std::uint32_t, VenueStats>& stats) {
    if (path.empty()) return false;
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        double venue = 0.0, orders = 0.0, fills = 0.0, rejects = 0.0;
        double fill_ratio = 1.0, reject_ratio = 0.0, rtt_ns = 0.0;
        if (!venue_json_num(line, "venue", &venue) ||
            !venue_json_num(line, "orders", &orders) ||
            !venue_json_num(line, "fills", &fills) ||
            !venue_json_num(line, "rejects", &rejects) ||
            !venue_json_num(line, "fill_ratio", &fill_ratio) ||
            !venue_json_num(line, "reject_ratio", &reject_ratio) ||
            !venue_json_num(line, "rtt_ns", &rtt_ns))
            continue; // torn/foreign line
        VenueStats s{};
        s.orders = static_cast<std::uint64_t>(orders);
        s.fills = static_cast<std::uint64_t>(fills);
        s.rejects = static_cast<std::uint64_t>(rejects);
        s.fill_ratio = fill_ratio;
        s.reject_ratio = reject_ratio;
        s.rtt_ns = rtt_ns;
        stats[static_cast<std::uint32_t>(venue)] = s;
    }
    return true;
}

} // namespace hft