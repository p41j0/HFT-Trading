#pragma once
// ML Alpha Strategy — linear scorer over a real-time feature vector.
//
// Design (zero-dependency MVP; ONNX upgrade path documented):
//   - Model: linear w·x + b loaded from a FLAT JSON file
//     {"w0":..., "w1":..., ..., "b":..., "threshold":...} — produced offline
//     by tools/train_linear_alpha.py (or exported from ONNX training).
//   - Features: the canonical 6-vector from hft::FeatureStore (single feature
//     pipeline shared with research; no duplicate rolling ring here):
//       x0 = (mid - rolling mean) / point_px   deviation
//       x1 = momentum over 1 tick,  points
//       x2 = momentum over 3 ticks, points
//       x3 = momentum over 7 ticks, points
//       x4 = last tick direction (-1/0/+1)
//       x5 = current spread in points
//   - Signal: score > +threshold -> BUY; score < -threshold -> SELL.
//   - All order/position math downstream stays EXACT integer (Px/Lots);
//     floats are confined to the feature/model space (the ML boundary).
//
// ONNX upgrade path: swap load_file() for onnxruntime inference (dynamic
// LoadLibrary) behind the same MlModel interface — feature vector unchanged.
//
// Online learning extension: MlModel::compute() and ::update() for gradient
// descent weight updates from PnL feedback, enabling incremental model refinement.
//
// NOTE (M2): the feature layout changed from the older 4-vector
// (dev, 3-tick, 7-tick, direction) to this 6-vector, so a model trained on the
// old layout must be retrained; models/eurusd_linear.json was migrated with
// w4/w5 = 0 (a neutral extension that keeps the same score).
#include "strategy.hpp"
#include "feature_store.hpp"
#include "kalman_scalar.hpp"

#include <string>
#include <vector>

namespace hft {

struct MlModel {
    std::vector<double> w;      // feature weights, in STANDARDISED space
    double b = 0.0;             // bias
    double threshold = 1.0;     // |score| gate for signal emission
    // Optional per-feature standardisation (M3). The model was trained on
    // z = (x - mean) / std, so the SAME transform must be applied at inference
    // and online update; otherwise the gradient sees a different scale than the
    // weights and fresh updates corrupt the model. Empty/short vectors = no
    // standardisation (identity), so old models keep working unchanged.
    std::vector<double> mean;   // per-feature mean (raw feature units)
    std::vector<double> std;    // per-feature std  (>0; missing/0 => 1)

    static MlModel load_file(const std::string& path); // flat JSON
    bool valid() const noexcept { return !w.empty(); }

    bool standardized() const noexcept {
        return !mean.empty() || !std.empty();
    }

    // Floor for a feature's std (in raw feature units, ~points). A feature that
    // barely varies (e.g. a constant spread) has std ~0; dividing by it would
    // turn a 1-point move into a z of millions and dominate the score. Clamp to
    // this floor. MUST match tools/train_linear_alpha.py kMinStd so training and
    // inference standardise identically.
    static constexpr double kMinStd = 1e-3;

    // z_i = (x_i - mean_i) / std_i, with a sane fallback to the raw value.
    double standardize(std::size_t i, double x) const noexcept {
        if (i >= w.size()) return 0.0;
        double mu = (i < mean.size()) ? mean[i] : 0.0;
        double sd = (i < std.size()) ? std[i] : 1.0;
        if (!(sd > kMinStd)) sd = (sd > 0.0 && sd < kMinStd)
                                    ? kMinStd   // near-constant: clamp, don't
                                    : 1.0;      // explode
        return (x - mu) / sd;
    }

    // Raw feature vector -> standardised vector of length w.size().
    std::vector<double> standardize_all(const std::vector<double>& x) const {
        std::vector<double> z(w.size(), 0.0);
        for (std::size_t i = 0; i < w.size(); ++i)
            z[i] = standardize(i, i < x.size() ? x[i] : 0.0);
        return z;
    }

    // Compute score: w·z + b, where z is the standardised feature vector.
    double compute(const std::vector<double>& x) const {
        double score = b;
        for (std::size_t i = 0; i < w.size(); ++i)
            score += w[i] * standardize(i, i < x.size() ? x[i] : 0.0);
        return score;
    }

    // Gradient descent update: w <- w - lr * (2*error*z + reg*w), z = the
    // standardised features. `x` is the RAW feature vector; standardisation is
    // applied here so the gradient lives in the same space as the weights.
    void update(const std::vector<double>& x, double error,
                double lr, double reg = 1e-4) {
        for (std::size_t i = 0; i < w.size() && i < x.size(); ++i) {
            const double z = standardize(i, x[i]);
            double grad = 2.0 * error * z + reg * w[i];
            w[i] -= lr * grad;
        }
        b -= lr * 2.0 * error;
    }
};

class MlAlphaStrategy final : public IStrategy {
public:
    MlAlphaStrategy(std::uint32_t venue,       // tick source venue
                    const char*   symbol,
                    std::int64_t  point_px,
                    const MlModel& model,
                    Lots          lot_micro,
                    std::size_t   window,      // rolling window (ticks)
                    // M1 gap-convergence label: a resolved signal waits this many
                    // ticks after the signal before it is labelled (horizon) and
                    // counts as a win when the deviation-from-mean shrinks by at
                    // least gap_label_points. horizon 0 disables M1 labelling
                    // (callers fall back to the PnL label). Additive with
                    // defaults so existing call sites compile unchanged.
                    std::size_t   gap_label_horizon   = 0,
                    std::int64_t  gap_label_points    = 1,
                    // M5 Kalman smoothing of the mid feeding the features. q/r
                    // are per-symbol noise variances in point^2; both 0 = OFF
                    // (raw mid, default). Additive with defaults.
                    double        kalman_q             = 0.0,
                    double        kalman_r             = 0.0);

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    // M1: when M1 labelling is enabled, drain the (features, label) samples the
    // strategy resolved from gap convergence over the horizon since the signal.
    // The engine feeds each one to update_with_label(). Empty when M1 is off.
    std::vector<std::pair<std::vector<double>, double>> take_resolved_labels();

    // Update the model from an explicit (features, label) pair: one SGD step
    // toward `label` in a bounded space (tanh of the raw score, so label +/-1
    // and prediction share units). Returns true when a step was applied, false
    // on the empty-model/features no-op. Used by the engine with the REAL
    // feature vector captured at entry (M0). This is the single update entry.
    bool update_with_label(const std::vector<double>& x, double label);
    MlModel model() const { return model_; }
    MlModel& model_mut() { return model_; }

    double        last_score() const noexcept { return last_score_; }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }
    // True when M1 gap-convergence labelling is active; the engine then skips
    // the PnL label at close so the two label sources never fight.
    bool          gap_label_enabled() const noexcept { return gap_label_horizon_ > 0; }
    // Actual feature vector used for the latest score, so the engine's online
    // feedback updates from REAL features (not a fabricated stand-in).
    const std::vector<double>& features() const noexcept { return last_features_; }
    // M3: a (score, features) snapshot taken the moment a signal is emitted, so
    // the engine stores the SIGNAL-TIME vector for the eventual fill instead of
    // whatever the feature ring holds when the fill report arrives several ticks
    // later.
    struct SignalSnapshot { double score = 0.0; std::vector<double> features; };
    SignalSnapshot snapshot() const {
        return SignalSnapshot{last_score_, last_features_};
    }
    double dev_metric() const override { return 0.0; }
    const char* symbol_name() const override { return symbol_; }

private:
    void evaluate();

    std::uint32_t venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    MlModel       model_;
    Lots          lot_micro_;

    double        last_score_ = 0.0;
    std::uint64_t ticks_seen_ = 0;
    std::optional<Signal> pending_;

    // Online learning state
    std::vector<double> last_features_;  // features from last evaluation for update

    // M1 gap-convergence labelling. Each emitted signal registers a pending
    // label resolved `gap_label_horizon_` TICKS later (not signals), so labels
    // resolve even when no further signal fires. At resolution the label
    // compares the current deviation from the mean against the deviation at
    // signal time.
    std::size_t  gap_label_horizon_ = 0;
    std::int64_t gap_label_points_  = 1;
    std::uint64_t signal_seq_ = 0;     // number of signals emitted so far
    FeatureStore  store_;              // canonical 6-feature pipeline (M2)
    KalmanScalar  mid_filter_;         // M5: optional mid smoothing (off = q/r 0)

    struct PendingLabel {
        std::uint64_t       resolve_at_tick = 0; // ticks_seen_ that resolves it
        std::vector<double> features;       // entry features (copied at signal)
        double              dev_points = 0.0; // signed deviation at signal time
        double              abs_dev_points = 0.0; // |deviation| at signal time
    };
    std::vector<PendingLabel> pending_labels_;
    std::vector<std::pair<std::vector<double>, double>> resolved_labels_;
};

} // namespace hft