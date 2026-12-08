#pragma once
// Ornstein-Uhlenbeck horizon helper (M4).
//
// A mean-reverting spread/gap is modelled as an OU process
//     dX = theta*(mu - X) dt + sigma dW
// whose mean-reversion half-life is
//     half_life = ln(2) / theta
// with theta in 1/ms. Rather than hand-tuning `close_gap_start_delay_ms`, the
// gap-convergence exit can wait for one half-life: the delay after which the
// expected gap has closed by half. Fitting theta is offline
// (tools/fit_ou_theta.py); the engine only needs the scalar here.
//
// Everything is pure arithmetic on doubles; no dependency, no state. The engine
// uses this to DERIVE the delay when `<SYM>.ou_theta` is set, and otherwise keeps
// the explicitly configured delay. Values are per symbol (each symbol has its own
// point_px and its own gap dynamics), never global.
#include <cmath>
#include <cstdint>

namespace hft {

// ln(2): half-life constant, exposed so the trainer and tests agree.
inline constexpr double kLn2 = 0.6931471805599453;

// Mean-reversion half-life in milliseconds from theta (1/ms).
// Returns 0 for a non-positive / non-finite theta (caller treats 0 as "no OU").
inline double ou_half_life_ms(double theta_per_ms) {
    if (!std::isfinite(theta_per_ms) || theta_per_ms <= 0.0) return 0.0;
    return kLn2 / theta_per_ms;
}

// Delay (ms) to wait for the gap to half-close, from theta, clamped into the
// engine's accepted close_gap_start_delay_ms window [0, 600000]. `scale`
// multiplies the half-life (e.g. 1.0 = one half-life, 0.5 = half a half-life to
// exit sooner). Returns 0 when theta is unusable so the caller falls back to the
// configured delay.
inline std::int64_t ou_close_gap_delay_ms(double theta_per_ms,
                                          double scale = 1.0) {
    const double hl = ou_half_life_ms(theta_per_ms);
    if (hl <= 0.0) return 0;
    if (!std::isfinite(scale) || scale <= 0.0) scale = 1.0;
    double ms = hl * scale;
    if (ms < 0.0) ms = 0.0;
    if (ms > 600000.0) ms = 600000.0;
    return static_cast<std::int64_t>(ms + 0.5);
}

// Estimate theta (1/ms) from an AR(1) fit of a sampled gap series at a known
// sample spacing `dt_ms`: x[t] = a + b*x[t-1]. For an OU process discretised at
// dt, b = exp(-theta*dt), so theta = -ln(b)/dt. Returns 0 unless 0 < b < 1
// (non-mean-reverting or explosive fits are rejected). Needs >= 3 samples.
inline double ou_theta_from_ar1(const double* x, std::size_t n, double dt_ms) {
    if (x == nullptr || n < 3 || !(dt_ms > 0.0)) return 0.0;
    double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    const double m = static_cast<double>(n - 1);
    for (std::size_t i = 1; i < n; ++i) {
        const double px = x[i - 1];
        const double cy = x[i];
        sx += px; sy += cy; sxx += px * px; sxy += px * cy;
    }
    const double denom = m * sxx - sx * sx;
    if (std::fabs(denom) < 1e-18) return 0.0; // degenerate (constant input)
    const double b = (m * sxy - sx * sy) / denom;
    if (!(b > 0.0) || !(b < 1.0)) return 0.0;  // not mean-reverting
    const double theta = -std::log(b) / dt_ms;
    return std::isfinite(theta) && theta > 0.0 ? theta : 0.0;
}

} // namespace hft
