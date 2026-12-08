#pragma once
// Cross-venue (pair) scorer for the ML gate (C).
//
// Pure, allocation-light, no I/O: given the two legs' latest quotes and a small
// rolling state, build the SAME 9-feature vector that tools/train_pair.py
// learned on and return a boolean verdict ("this gap candidate is likely to
// converge enough to be worth taking"). The engine calls it once per candidate
// tick and forwards the verdict via TwoLegSpreadStrategy::set_ml_verdict().
//
// Feature order MUST match tools/train_pair.py build_features():
//   0 gap_ab   = (bid_b - ask_a) / point
//   1 gap_ba   = (bid_a - ask_b) / point
//   2 mid_gap  = (mid_a - mid_b) / point
//   3 z_mid_gap (rolling mean/std over z_window)
//   4 spread_a = (ask_a - bid_a) / point
//   5 spread_b = (ask_b - bid_b) / point
//   6 latency_ms       = local A-vs-B age (ms, signed)
//   7 log_latency      = log1p(|latency_ms|)
//   8 tick_interval_ms = B evaluation interval (ms)
//   9 d(gap_ab)        = gap_ab change over 10 rows (momentum)
//  10 d(gap_ba)        = gap_ba change over 10 rows
//
// This order MUST match tools/train_pair.py exactly (it appends timing at 6..8
// then momentum at 9,10). A silent reorder would degrade the model; the layout
// is checked against the model's weight count and the feature count constant.
#include "ml_strategy.hpp"   // MlModel
#include "types.hpp"         // Px, Nanos

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace hft {

struct PairScorerState {
    double point_px = 1.0;
    std::size_t z_window = 96;
    // rolling mid_gap for z-score
    std::deque<double> mid_gap_win;
    // last 11 (gap_ab,gap_ba) samples for the 10-row momentum
    std::deque<std::pair<double, double>> gap_hist;
    Nanos last_b_ns = 0;   // previous B tick time (for interval)
    Nanos last_tick_ns = 0; // previous evaluation tick (for latency)

    void reset(std::int64_t point_px_, std::size_t zw) {
        point_px = point_px_ > 0 ? static_cast<double>(point_px_) : 1.0;
        z_window = zw ? zw : 96;
        mid_gap_win.clear();
        gap_hist.clear();
        last_b_ns = 0;
        last_tick_ns = 0;
    }
};

// Number of features the shipped pair models use.
inline constexpr std::size_t kPairFeatureCount = 11;

// Build the feature vector from the two legs. `tick_ns` is the evaluation tick
// time; `b_changed` indicates the B leg printed on this call (so its interval
// is meaningful). Returns false if the model's expected width does not match,
// so the caller can fail safe (treat as "no verdict" / allow).
inline bool build_pair_features(PairScorerState& st,
                                std::uint32_t venue_a, Px bid_a, Px ask_a,
                                std::uint32_t venue_b, Px bid_b, Px ask_b,
                                Nanos tick_ns, bool b_changed,
                                const MlModel& model,
                                std::vector<double>& out) {
    if (bid_a <= 0 || bid_b <= 0 || ask_a < bid_a || ask_b < bid_b)
        return false;
    if (model.w.size() != kPairFeatureCount)
        return false; // layout mismatch: refuse rather than miscompute

    const double pt = st.point_px;
    const double mid_a = static_cast<double>(bid_a + ask_a) * 0.5;
    const double mid_b = static_cast<double>(bid_b + ask_b) * 0.5;
    const double gap_ab = static_cast<double>(bid_b - ask_a) / pt;
    const double gap_ba = static_cast<double>(bid_a - ask_b) / pt;
    const double mid_gap = (mid_a - mid_b) / pt;

    st.mid_gap_win.push_back(mid_gap);
    while (st.mid_gap_win.size() > st.z_window) st.mid_gap_win.pop_front();
    double sum = 0.0;
    for (double v : st.mid_gap_win) sum += v;
    const double mean = sum / static_cast<double>(st.mid_gap_win.size());
    double var = 0.0;
    for (double v : st.mid_gap_win) { const double d = v - mean; var += d * d; }
    const double sd = std::sqrt(var / static_cast<double>(st.mid_gap_win.size()));
    const double z = sd > 1e-12 ? (mid_gap - mean) / sd : 0.0;

    st.gap_hist.push_back({gap_ab, gap_ba});
    while (st.gap_hist.size() > 11) st.gap_hist.pop_front();
    const double dgab = (st.gap_hist.size() > 10)
                            ? gap_ab - st.gap_hist.front().first : 0.0;
    const double dgba = (st.gap_hist.size() > 10)
                            ? gap_ba - st.gap_hist.front().second : 0.0;

    // Timing (local): latency = how far the older leg is behind this tick.
    double latency_ms = 0.0;
    if (st.last_tick_ns != 0 && tick_ns > st.last_tick_ns)
        latency_ms = static_cast<double>(tick_ns - st.last_tick_ns) / 1e6;
    double interval_ms = 0.0;
    if (b_changed && st.last_b_ns != 0 && tick_ns > st.last_b_ns)
        interval_ms = static_cast<double>(tick_ns - st.last_b_ns) / 1e6;
    if (b_changed) st.last_b_ns = tick_ns;
    st.last_tick_ns = tick_ns;

    out.assign({
        gap_ab, gap_ba, mid_gap, z,
        static_cast<double>(ask_a - bid_a) / pt,
        static_cast<double>(ask_b - bid_b) / pt,
        latency_ms,
        std::log1p(std::fabs(latency_ms)),
        interval_ms,
        dgab, dgba});
    (void)venue_a; (void)venue_b;
    return true;
}

// Verdict: allow the trade if the model's score for the CURRENT candidate
// favours convergence, i.e. score >= model.threshold for whichever direction
// actually has the executable gap. Returns false (veto) when the model is
// invalid or the layout mismatches — the caller decides policy.
inline bool pair_verdict(PairScorerState& st,
                         Px bid_a, Px ask_a, Px bid_b, Px ask_b,
                         Nanos tick_ns, bool b_changed,
                         const MlModel& model) {
    if (!model.valid() || model.w.size() != kPairFeatureCount)
        return false;
    std::vector<double> x;
    if (!build_pair_features(st, 0, bid_a, ask_a, 0, bid_b, ask_b,
                             tick_ns, b_changed, model, x))
        return false;
    const double score = model.compute(x);
    return score >= model.threshold;
}

} // namespace hft
