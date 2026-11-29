#pragma once
// S7 Session Control: equity-in-points trailing drawdown gate (WP7 parity).
//
// InitialBalancePt is the synthetic starting equity of the session, measured
// in price points -- not account currency. Session equity is:
//
//   equity_pt = InitialBalancePt + closed profit + floating profit
//
// all in points. The stop threshold trails the highest equity seen:
//
//   threshold_pt = peak_pt - peak_pt * MaximumDrawdown / 100
//
// While equity is at or below the threshold, NEW entries are blocked. Open
// positions keep running their normal exit rules (TP/SL, combined gap, smart
// close, emergency flatten); this gate never traps risk. WP7 documents the
// block as lasting until the tab is restarted, so this class latches once
// tripped. Restarting the engine resets it.
//
// A zero initial balance or a zero percentage disables the gate. The WP7
// edge case "InitialBalancePt=0 with drawdown enabled blocks immediately" is
// rejected by validate() instead of silently blocking every order.
#include <cmath>
#include <cstdint>
#include <string>

namespace hft {

struct SessionControlConfig {
    double initial_balance_pt = 0.0;
    double max_drawdown_pct   = 0.0;

    bool enabled() const noexcept {
        return initial_balance_pt > 0.0 && max_drawdown_pct > 0.0;
    }

    // Fail-closed validation for operator input. `initial=0, pct=0` is the
    // explicit disabled state; a percentage without a positive anchor is a
    // configuration error (WP7 would stop trading immediately).
    bool validate(std::string* error = nullptr) const {
        const auto fail = [&](const char* message) {
            if (error != nullptr) *error = message;
            return false;
        };
        if (!std::isfinite(initial_balance_pt) || initial_balance_pt < 0.0)
            return fail("session_initial_balance_pt must be finite and >= 0");
        if (!std::isfinite(max_drawdown_pct) || max_drawdown_pct < 0.0 ||
            max_drawdown_pct > 100.0)
            return fail("session_max_drawdown_pct must be 0..100");
        if (max_drawdown_pct > 0.0 && initial_balance_pt <= 0.0)
            return fail("session_max_drawdown_pct needs "
                        "session_initial_balance_pt > 0");
        return true;
    }
};

class SessionControl {
public:
    void configure(const SessionControlConfig& cfg) noexcept {
        cfg_ = cfg;
        reset();
    }

    void reset() noexcept {
        equity_pt_    = cfg_.initial_balance_pt;
        peak_pt_      = cfg_.initial_balance_pt;
        threshold_pt_ = compute_threshold(peak_pt_);
        blocked_      = false;
        updates_      = 0;
    }

    // Feed the current session equity (initial + closed + floating) in
    // points. Returns true exactly once: on the update that latches the gate.
    bool update(double equity_pt) noexcept {
        if (!cfg_.enabled() || !std::isfinite(equity_pt)) return false;
        equity_pt_ = equity_pt;
        ++updates_;
        if (equity_pt_ > peak_pt_) {
            peak_pt_      = equity_pt_;
            threshold_pt_ = compute_threshold(peak_pt_);
        }
        if (!blocked_ && equity_pt_ <= threshold_pt_) {
            blocked_ = true;
            return true;
        }
        return false;
    }

    bool          enabled()          const noexcept { return cfg_.enabled(); }
    bool          blocked()          const noexcept { return blocked_; }
    double        initial_balance_pt() const noexcept {
        return cfg_.initial_balance_pt;
    }
    double        max_drawdown_pct() const noexcept {
        return cfg_.max_drawdown_pct;
    }
    double        equity_pt()   const noexcept { return equity_pt_; }
    double        peak_pt()     const noexcept { return peak_pt_; }
    double        threshold_pt() const noexcept { return threshold_pt_; }
    std::uint64_t updates()     const noexcept { return updates_; }

private:
    double compute_threshold(double peak) const noexcept {
        if (peak <= 0.0) return 0.0;
        return peak - peak * (cfg_.max_drawdown_pct / 100.0);
    }

    SessionControlConfig cfg_{};
    double        equity_pt_    = 0.0;
    double        peak_pt_      = 0.0;
    double        threshold_pt_ = 0.0;
    bool          blocked_      = false;
    std::uint64_t updates_      = 0;
};

} // namespace hft
