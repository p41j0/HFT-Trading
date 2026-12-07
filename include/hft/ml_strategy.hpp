#pragma once
// ML Alpha Strategy — linear scorer over a real-time feature vector.
//
// Design (zero-dependency MVP; ONNX upgrade path documented):
//   - Model: linear w·x + b loaded from a FLAT JSON file
//     {"w0":..., "w1":..., ..., "b":..., "threshold":...} — produced offline
//     by tools/train_linear_alpha.py (or exported from ONNX training).
//   - Features (real-time pipeline, computed from the rolling mid window):
//       x0 = (mid - mean) / point_px        deviation from rolling mean
//       x1 = (mid - mid[-3]) / point_px     short momentum
//       x2 = (mid - mid[-7]) / point_px       long momentum
//       x3 = direction of last tick change  (+1/-1)
//   - Signal: score > +threshold -> BUY; score < -threshold -> SELL.
//   - All order/position math downstream stays EXACT integer (Px/Lots);
//     floats are confined to the feature/model space (the ML boundary).
//
// ONNX upgrade path: swap load_file() for onnxruntime inference (dynamic
// LoadLibrary) behind the same MlModel interface — feature vector unchanged.
//
// Online learning extension: MlModel::compute() and ::update() for gradient
// descent weight updates from PnL feedback, enabling incremental model refinement.
#include "strategy.hpp"

#include <string>
#include <vector>

namespace hft {

struct MlModel {
    std::vector<double> w;      // feature weights [x0..xN-1]
    double b = 0.0;             // bias
    double threshold = 1.0;     // |score| gate for signal emission

    static MlModel load_file(const std::string& path); // flat JSON
    bool valid() const noexcept { return !w.empty(); }

    // Compute score: w·x + b
    double compute(const std::vector<double>& x) const {
        double score = b;
        for (std::size_t i = 0; i < w.size(); ++i) {
            score += w[i] * (i < x.size() ? x[i] : 0.0);
        }
        return score;
    }

    // Gradient descent update: w <- w - lr * (2*error*x + reg*w)
    void update(const std::vector<double>& x, double error,
                double lr, double reg = 1e-4) {
        for (std::size_t i = 0; i < w.size() && i < x.size(); ++i) {
            double grad = 2.0 * error * x[i] + reg * w[i];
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
                    std::size_t   window);     // rolling window (ticks)

    void on_tick(const TickData& tick) override;
    std::optional<Signal> poll_signal() override;

    // Online learning feedback interface
    void update_from_feedback(double realized_pnl, double predicted_return);
    // Update the model from an explicit (features, label) pair: one SGD step
    // toward `label` in a bounded space (tanh of the raw score, so label +/-1
    // and prediction share units). Returns true when a step was applied, false
    // on the empty-model/features no-op. Used by the engine with the REAL
    // feature vector captured at entry (M0).
    bool update_with_label(const std::vector<double>& x, double label);
    MlModel model() const { return model_; }
    MlModel& model_mut() { return model_; }

    double        last_score() const noexcept { return last_score_; }
    std::uint64_t ticks_seen() const noexcept { return ticks_seen_; }
    // Actual feature vector used for the latest score, so the engine's online
    // feedback updates from REAL features (not a fabricated stand-in).
    const std::vector<double>& features() const noexcept { return last_features_; }
    double dev_metric() const override { return 0.0; }
    const char* symbol_name() const override { return symbol_; }

private:
    void evaluate();

    std::uint32_t venue_;
    char          symbol_[12];
    std::int64_t  point_px_;
    MlModel       model_;
    Lots          lot_micro_;

    // rolling mid window (fixed size = window_)
    std::vector<Px> ring_;
    std::size_t     head_   = 0;
    std::size_t     filled_ = 0;
    std::int64_t    sum_    = 0;
    std::size_t     window_ = 32;

    double        last_score_ = 0.0;
    std::uint64_t ticks_seen_ = 0;
    std::optional<Signal> pending_;

    // Online learning state
    std::vector<double> last_features_;  // features from last evaluation for update
};

} // namespace hft