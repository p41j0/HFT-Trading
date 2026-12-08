#pragma once
// Scalar Kalman filter for a slowly-moving price/state (M5).
//
// Purpose: smooth a noisy scalar (e.g. the mid price feeding the feature
// pipeline) with a 1-D constant-velocity-free Kalman filter: a random-walk
// state x with per-step process noise q and measurement noise r. This is the
// "Kalman scalar (no Eigen)" option — pure arithmetic, no dependency, no
// allocation:
//
//   predict: P = P + q
//   update:  K = P / (P + r)
//            x = x + K*(z - x)
//            P = (1 - K)*P
//
// Q/R are per symbol (each symbol has its own tick noise / drift); the engine
// builds one filter per ml_alpha engine from <SYM>.kalman_q / <SYM>.kalman_r.
// Default is OFF: q = r = 0 means the filter is not created and the raw quote
// flows through unchanged, so enabling Kalman is always an explicit opt-in.
//
// Note on latency: a smoother necessarily lags a step edge (a genuine gap can
// look like noise). That is why this is off by default and tunable; a large r
// (trust the model more than the measurement) smooths harder, a large q (trust
// the new measurement) tracks faster.
#include <cmath>

namespace hft {

class KalmanScalar {
public:
    KalmanScalar() = default;

    // q = process noise variance per step, r = measurement noise variance.
    // Both must be > 0 for the filter to do anything.
    KalmanScalar(double q, double r) : q_(sanitize(q)), r_(sanitize(r)) {}

    bool enabled() const noexcept { return q_ > 0.0 && r_ > 0.0; }
    double q() const noexcept { return q_; }
    double r() const noexcept { return r_; }

    void reset(double x0 = 0.0, double p0 = 1.0) noexcept {
        x_ = x0;
        p_ = p0 > 0.0 ? p0 : 1.0;
        init_ = true;
    }

    // Feed a measurement; returns the filtered estimate. Before the first call
    // the estimate is the measurement itself (no transient from 0).
    double update(double z) noexcept {
        if (!enabled()) return z;
        if (!init_) {
            x_ = z;
            init_ = true;
            return x_;
        }
        // predict
        p_ += q_;
        // correct
        const double s = p_ + r_;
        const double k = s > 0.0 ? p_ / s : 0.0;
        x_ += k * (z - x_);
        p_ = (1.0 - k) * p_;
        return x_;
    }

    double value() const noexcept { return x_; }
    double variance() const noexcept { return p_; }

private:
    static double sanitize(double v) {
        return (std::isfinite(v) && v > 0.0) ? v : 0.0;
    }

    double q_ = 0.0;
    double r_ = 0.0;
    double x_ = 0.0;
    double p_ = 1.0;
    bool   init_ = false;
};

} // namespace hft
