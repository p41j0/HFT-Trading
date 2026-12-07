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
    return m;
}

// --- MlAlphaStrategy ---------------------------------------------------------

MlAlphaStrategy::MlAlphaStrategy(std::uint32_t venue, const char* symbol,
                                 std::int64_t point_px, const MlModel& model,
                                 Lots lot_micro, std::size_t window,
                                 std::size_t gap_label_horizon,
                                 std::int64_t gap_label_points)
    : venue_(venue),
      point_px_(point_px),
      model_(model),
      lot_micro_(lot_micro),
      window_(window ? window : 32),
      gap_label_horizon_(gap_label_horizon),
      gap_label_points_(gap_label_points > 0 ? gap_label_points : 1) {
    std::strncpy(symbol_, symbol, sizeof(symbol_) - 1);
    symbol_[sizeof(symbol_) - 1] = '\0';
    ring_.assign(window_, 0);
}

void MlAlphaStrategy::on_tick(const TickData& tick) {
    if (!symbol_eq(tick.symbol, symbol_)) return;
    if (tick.venue_id != venue_) return;
    ++ticks_seen_;

    const Px mid = (tick.bid + tick.ask) / 2;
    if (filled_ >= ring_.size()) {
        sum_ -= ring_[head_];
        ring_[head_] = mid;
        sum_ += mid;
        head_ = (head_ + 1) % ring_.size();
    } else {
        ring_[head_] = mid;
        sum_ += mid;                  // BUGFIX: accumulate the rolling sum
        head_ = (head_ + 1) % ring_.size();
        ++filled_;
    }
    evaluate();

    // M1: resolve any pending gap labels whose horizon elapsed at this tick.
    if (gap_label_horizon_ > 0 && !pending_labels_.empty()) {
        const std::int64_t denom = filled_ > 0 ? static_cast<std::int64_t>(filled_) : 1;
        const double dev_now = static_cast<double>(mid - (sum_ / denom)) /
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
    if (!model_.valid() || filled_ < 2) return;

    const std::size_t n = ring_.size();
    const std::size_t last = (head_ + n - 1) % n; // newest mid
    const Px mid = ring_[last];
    const Px mean = filled_ >= 2 ? sum_ / static_cast<std::int64_t>(filled_) : mid;

    // --- feature pipeline (real-time, doubles confined to ML space) ---
    const auto at = [&](std::size_t back) -> Px {
        if (filled_ <= back) return mid; // insufficient history: neutral
        return ring_[(last + n - back) % n];
    };
    const double f0 = static_cast<double>(mid - mean) /
                      static_cast<double>(point_px_);
    const double f1 = static_cast<double>(mid - at(3)) /
                      static_cast<double>(point_px_);
    const double f2 = static_cast<double>(mid - at(7)) /
                      static_cast<double>(point_px_);
    const double f3 = static_cast<double>((at(0) - at(1)) > 0 ? 1 : 0);

    last_features_ = {f0, f1, f2, f3};
    last_dev_ = {f0}; // signed deviation from the mean in points (for M1 label)

    // --- score: w·x + b (pad with 0 if the model expects more features) ---
    double score = model_.b;
    for (std::size_t i = 0; i < model_.w.size(); ++i)
        score += model_.w[i] * (i < last_features_.size() ? last_features_[i] : 0.0);
    last_score_ = score;

    // M1: register a pending gap-convergence label at every signed signal that
    // actually fires, resolved `gap_label_horizon_` signals later by on_tick.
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

void MlAlphaStrategy::update_from_feedback(double realized_pnl, double predicted_return) {
    if (last_features_.empty()) return;

    // Prediction error: difference between realized PnL and predicted return scaled by threshold
    // Scale predicted_return to PnL-equivalent: predicted_return * avg_position_value
    // For simplicity, treat predicted_return as proxy for PnL direction/magnitude
    double error = realized_pnl - (predicted_return * 1000.0); // scale factor

    // Online gradient descent update
    model_.update(last_features_, error, 1e-5, 1e-4);
}

bool MlAlphaStrategy::update_with_label(const std::vector<double>& x,
                                        double label) {
    if (x.empty() || model_.w.empty()) return false;
    // Score the SAME feature vector, then take one SGD step toward the label.
    // The raw score is in price-point units (features are Δ/point_px, so
    // magnitudes reach tens), while `label` is +/-1 or a gap-convergence target
    // in [-1, +1]. Squash the score with tanh so label and prediction share
    // units; without this a correct large score is punished (score 20, label
    // +1 -> error -19) and drives every weight toward zero. A small lr keeps it
    // stable in tick time; regularization damps weight drift.
    const double pred = model_.compute(x); // w·x + b, raw score
    const double p    = std::tanh(pred);   // bounded prediction in [-1, +1]
    // MlModel::update() applies w -= lr*(2*error*x), i.e. descent on
    // (error)^2. So `error` must be (prediction - label): a prediction below
    // the label then pushes weights UP toward it. (The previous
    // `label - pred` was gradient ASCENT and moved weights the wrong way.)
    double error      = p - label;
    if (error >  2.0) error =  2.0;        // clamp: |label|<=1, |p|<1
    if (error < -2.0) error = -2.0;
    model_.update(x, error, 1e-5, 1e-4);
    return true;
}

} // namespace hft
