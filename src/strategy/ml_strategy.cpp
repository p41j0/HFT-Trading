#include "hft/ml_strategy.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

namespace hft {
namespace {

// Flat-JSON numeric lookup: "key":value (no nesting, numbers only).
double json_num(const std::string& s, const std::string& key, double def) {
    const std::string pat = "\"" + key + "\"";
    const std::size_t p = s.find(pat);
    if (p == std::string::npos) return def;
    const std::size_t colon = s.find(':', p);
    if (colon == std::string::npos) return def;
    const std::size_t v = colon + 1;
    const std::size_t e = std::min(s.find(',', v), s.find('}', v));
    if (e == std::string::npos) return def;
    return std::strtod(s.substr(v, e - v).c_str(), nullptr);
}

// Flat-JSON numeric array: "key":[a, b, c] (numbers only, no nesting).
std::vector<double> json_num_array(const std::string& s,
                                   const std::string& key) {
    std::vector<double> out;
    const std::string pat = "\"" + key + "\"";
    const std::size_t p = s.find(pat);
    if (p == std::string::npos) return out;
    const std::size_t colon = s.find(':', p);
    if (colon == std::string::npos) return out;
    const std::size_t open = s.find('[', colon);
    if (open == std::string::npos) return out;
    const std::size_t close = s.find(']', open);
    if (close == std::string::npos) return out;
    const char* cur = s.c_str() + open + 1;
    const char* end = s.c_str() + close;
    while (cur < end) {
        char* next = nullptr;
        const double v = std::strtod(cur, &next);
        if (next == cur) { ++cur; continue; } // skip separators / whitespace
        out.push_back(v);
        cur = next;
    }
    return out;
}

} // namespace

// --- MlModel methods ----------------------------------------------------------

MlModel MlModel::load_file(const std::string& path) {
    MlModel m;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return m;
    std::string s;
    char buf[4096];
    std::size_t total = 0;
    for (;;) {
        const std::size_t n = std::fread(buf, 1, sizeof(buf), f);
        s.append(buf, n);
        total += n;
        if (n < sizeof(buf)) break;
        if (total > (1u << 20)) break; // 1 MiB safety
    }
    std::fclose(f);

    // weights: flat keys w0..w31 until a key is missing
    for (int i = 0; i < 32; ++i) {
        const std::string key = "w" + std::to_string(i);
        const std::string pat = "\"" + key + "\"";
        if (s.find(pat) == std::string::npos) break;
        m.w.push_back(json_num(s, key, 0.0));
    }
    m.b         = json_num(s, "b", 0.0);
    m.threshold = json_num(s, "threshold", 1.0);
    // M3: optional per-feature standardisation (trained on z = (x-mean)/std).
    m.mean = json_num_array(s, "mean");
    m.std  = json_num_array(s, "std");
    return m;
}

// --- MlAlphaStrategy ---------------------------------------------------------

MlAlphaStrategy::MlAlphaStrategy(std::uint32_t venue, const char* symbol,
                                 std::int64_t point_px, const MlModel& model,
                                 Lots lot_micro, std::size_t window,
                                 std::size_t gap_label_horizon,
                                 std::int64_t gap_label_points,
                                 double kalman_q,
                                 double kalman_r)
    : venue_(venue),
      point_px_(point_px),
      model_(model),
      lot_micro_(lot_micro),
      gap_label_horizon_(gap_label_horizon),
      gap_label_points_(gap_label_points > 0 ? gap_label_points : 1),
      store_(window ? window : 32),
      mid_filter_(kalman_q, kalman_r) {
    std::strncpy(symbol_, symbol, sizeof(symbol_) - 1);
    symbol_[sizeof(symbol_) - 1] = '\0';
}

void MlAlphaStrategy::on_tick(const TickData& tick) {
    if (!symbol_eq(tick.symbol, symbol_)) return;
    if (tick.venue_id != venue_) return;
    ++ticks_seen_;

    // Single feature pipeline: the canonical FeatureStore owns the rolling
    // mean/momentum/spread/direction (no duplicate ring here).
    if (mid_filter_.enabled()) {
        // M5: smooth the mid (Kalman) before it enters the feature pipeline,
        // preserving the half-spread. Off by default, so this is a no-op unless
        // q/r were configured per symbol.
        const Px half_spread = (tick.ask - tick.bid) / 2;
        const double z = static_cast<double>((tick.bid + tick.ask) / 2);
        const double filt = mid_filter_.update(z);
        const Px mid = static_cast<Px>(std::llround(filt));
        store_.on_tick(mid - half_spread, mid + half_spread, point_px_);
    } else {
        store_.on_tick(tick.bid, tick.ask, point_px_);
    }
    evaluate();

    // M1: resolve any pending gap labels whose horizon elapsed at this tick.
    if (gap_label_horizon_ > 0 && !pending_labels_.empty()) {
        const double dev_now =
            (static_cast<double>(store_.last_mid() - store_.mean_mid())) /
            static_cast<double>(point_px_);
        for (auto it = pending_labels_.begin(); it != pending_labels_.end();) {
            if (ticks_seen_ >= it->resolve_at_tick) {
                // Win = the deviation from the mean contracted by at least
                // gap_label_points over the horizon. |dev_now| and the entry
                // magnitude share the same point scale and signed direction.
                const double shrink = it->abs_dev_points - std::fabs(dev_now);
                const double label  = (shrink >=
                                       static_cast<double>(gap_label_points_))
                                          ? 1.0 : -1.0;
                resolved_labels_.emplace_back(std::move(it->features), label);
                it = pending_labels_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void MlAlphaStrategy::evaluate() {
    if (!model_.valid() || store_.count() < 2) return;

    // --- canonical 6-feature vector (doubles confined to ML space) ---
    double f[FeatureStore::kCount] = {};
    store_.features(f);
    const double f0 = f[0]; // deviation from mean, points (basis of M1 label)
    last_features_.assign(f, f + FeatureStore::kCount);

    // --- score: w·z + b, standardisation applied inside compute() (M3). ---
    // last_features_ stays RAW (M1 labels on raw points; update() standardises).
    const double score = model_.compute(last_features_);
    last_score_ = score;

    // M1: register a pending gap-convergence label at every signed signal that
    // actually fires, resolved `gap_label_horizon_` ticks later by on_tick.
    const bool fired_buy  = score >  model_.threshold;
    const bool fired_sell = score < -model_.threshold;
    if (gap_label_horizon_ > 0 && (fired_buy || fired_sell)) {
        PendingLabel pl;
        pl.resolve_at_tick = ticks_seen_ + gap_label_horizon_;
        pl.features       = last_features_;
        pl.dev_points     = f0;
        pl.abs_dev_points = std::fabs(f0);
        pending_labels_.push_back(std::move(pl));
        ++signal_seq_;
    }

    Signal sig{};
    std::strncpy(sig.symbol, symbol_, sizeof(sig.symbol) - 1);
    sig.qty      = lot_micro_;
    sig.venue_id = venue_;

    if (fired_buy) {
        sig.side            = Side::Buy;
        sig.reference_price = 0; // venue best quote at execution
        sig.confidence      = std::min(1.0, score / (2.0 * model_.threshold));
        pending_ = sig;
    } else if (fired_sell) {
        sig.side            = Side::Sell;
        sig.reference_price = 0;
        sig.confidence      = std::min(1.0, -score / (2.0 * model_.threshold));
        pending_ = sig;
    }
}

std::optional<Signal> MlAlphaStrategy::poll_signal() {
    return std::exchange(pending_, std::nullopt);
}

std::vector<std::pair<std::vector<double>, double>>
MlAlphaStrategy::take_resolved_labels() {
    std::vector<std::pair<std::vector<double>, double>> out;
    out.swap(resolved_labels_);
    return out;
}

// --- Online learning feedback ------------------------------------------------

bool MlAlphaStrategy::update_with_label(const std::vector<double>& x,
                                        double label) {
    if (x.empty() || model_.w.empty()) return false;
    // Score the SAME feature vector, then take one SGD step toward the label.
    // With M3 standardisation the score is in z-units (dimensionless), still
    // unbounded and generally not on the label's scale, while `label` is +/-1 or
    // a gap-convergence target in [-1, +1]. Squash with tanh so label and
    // prediction share units; without this a correct large score is punished
    // (score 20, label +1 -> error -19) and drives every weight toward zero. A
    // small lr keeps it stable in tick time; regularization damps weight drift.
    const double pred = model_.compute(x); // w·z + b, z standardised inside
    const double p    = std::tanh(pred);   // bounded prediction in [-1, +1]
    // MlModel::update() applies w -= lr*(2*error*z), i.e. descent on
    // (error)^2 in standardised space. So `error` must be (prediction - label):
    // a prediction below the label then pushes weights UP toward it. (The
    // previous `label - pred` was gradient ASCENT and moved weights the wrong
    // way.) `x` is RAW; update() standardises it with the model's own mean/std.
    double error      = p - label;
    if (error >  2.0) error =  2.0;        // clamp: |label|<=1, |p|<1
    if (error < -2.0) error = -2.0;
    model_.update(x, error, 1e-5, 1e-4);
    return true;
}

} // namespace hft
