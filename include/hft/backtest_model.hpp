#pragma once
// S21 per-provider execution model for hft_backtest.
//
// The live engine treats each venue as a separate broker: a quote can be
// older, an entry can fill later, and an exit can slip more at one venue than
// another. The backtester used to apply one global latency/slippage/fee to
// every leg. This header keeps that global value as the fallback and resolves
// a model per venue:
//
//   backtest_latency_ms           default open/close latency
//   backtest_slippage_points      default adverse slip
//   backtest_max_slippage_points  adverse-slip cap (default = slippage)
//   backtest_zero_slip_pct        chance of a zero-slip fill
//   backtest_fee_per_lot          fee per side
//   backtest_commission_per_lot   commission per side
//   backtest.venue<ID>.open_latency_ms | close_latency_ms | latency_ms
//   backtest.venue<ID>.slippage_points | max_slippage_points |
//   backtest.venue<ID>.zero_slip_pct | fee_per_lot | commission_per_lot
//
// The slippage draw is deterministic and seeded by backtest_seed, so a report
// can be reproduced. `latency_ms` at a venue sets both open and close unless
// the split keys are present.
#include "hft/config.hpp"
#include "hft/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace hft {

struct BacktestVenueModel {
    double open_latency_ms       = 150.0;
    double close_latency_ms      = 150.0;
    double slippage_points       = 2.0;
    double max_slippage_points   = 2.0;
    double zero_slip_pct         = 0.0;
    double fee_per_lot           = 0.0;
    double commission_per_lot    = 0.0;

    Nanos open_latency_ns() const noexcept {
        return static_cast<Nanos>(
            std::llround(open_latency_ms * 1.0e6));
    }
    Nanos close_latency_ns() const noexcept {
        return static_cast<Nanos>(
            std::llround(close_latency_ms * 1.0e6));
    }
    double round_trip_cost_per_lot() const noexcept {
        return 2.0 * (fee_per_lot + commission_per_lot);
    }
    bool valid() const noexcept {
        return std::isfinite(open_latency_ms) &&
               std::isfinite(close_latency_ms) &&
               std::isfinite(slippage_points) &&
               std::isfinite(max_slippage_points) &&
               std::isfinite(zero_slip_pct) &&
               std::isfinite(fee_per_lot) &&
               std::isfinite(commission_per_lot) &&
               open_latency_ms >= 0.0 && open_latency_ms <= 3600000.0 &&
               close_latency_ms >= 0.0 && close_latency_ms <= 3600000.0 &&
               slippage_points >= 0.0 && slippage_points <= 9.0e15 &&
               max_slippage_points >= slippage_points &&
               max_slippage_points <= 9.0e15 &&
               zero_slip_pct >= 0.0 && zero_slip_pct <= 100.0 &&
               fee_per_lot >= 0.0 && fee_per_lot <= 1.0e12 &&
               commission_per_lot >= 0.0 &&
               commission_per_lot <= 1.0e12;
    }
};

struct BacktestModels {
    std::uint64_t seed = 1;
    BacktestVenueModel fallback{};
    std::map<std::uint32_t, BacktestVenueModel> venues;

    const BacktestVenueModel& for_venue(std::uint32_t venue_id) const {
        const auto it = venues.find(venue_id);
        return it == venues.end() ? fallback : it->second;
    }
};

inline std::uint64_t backtest_rng_next(std::uint64_t& state) noexcept {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 2685821657736338717ULL;
}

inline double backtest_rng_unit(std::uint64_t& state) noexcept {
    return static_cast<double>(backtest_rng_next(state) >> 11) *
           (1.0 / 9007199254740992.0);
}

inline std::int64_t backtest_draw_slippage(
    const BacktestVenueModel& model, std::uint64_t& state) noexcept {
    const double base = std::max(0.0, model.slippage_points);
    if (model.max_slippage_points <= base)
        return static_cast<std::int64_t>(std::llround(base));

    const double u = backtest_rng_unit(state) * 100.0;
    if (model.zero_slip_pct > 0.0 && u < model.zero_slip_pct)
        return 0;

    const double span = 100.0 - std::max(0.0, model.zero_slip_pct);
    const double v = span > 0.0
        ? (u - std::max(0.0, model.zero_slip_pct)) / span
        : 0.0;
    const double slip = base +
        std::max(0.0, std::min(1.0, v)) *
        (model.max_slippage_points - base);
    return static_cast<std::int64_t>(std::llround(slip));
}

inline double backtest_cfg_num(const AppConfig& cfg,
                               const std::string& key, double def) {
    return lookup_num(cfg.raw, key, def);
}

inline bool load_backtest_models(
    const AppConfig& cfg, const std::vector<std::uint32_t>& venue_ids,
    BacktestModels* out, std::string* error = nullptr) {
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) *error = message;
        return false;
    };
    if (out == nullptr) return fail("output is null");

    BacktestModels models{};
    const double seed_raw =
        backtest_cfg_num(cfg, "backtest_seed", 1.0);
    if (!std::isfinite(seed_raw) || seed_raw < 0.0 ||
        seed_raw > 9.0e15)
        return fail("backtest_seed must be finite and >= 0");
    models.seed = static_cast<std::uint64_t>(seed_raw);

    BacktestVenueModel base{};
    base.open_latency_ms =
        backtest_cfg_num(cfg, "backtest_latency_ms", 150.0);
    base.close_latency_ms =
        backtest_cfg_num(cfg, "backtest_close_latency_ms",
                         base.open_latency_ms);
    base.slippage_points =
        backtest_cfg_num(cfg, "backtest_slippage_points", 2.0);
    base.max_slippage_points =
        backtest_cfg_num(cfg, "backtest_max_slippage_points",
                         base.slippage_points);
    base.zero_slip_pct =
        backtest_cfg_num(cfg, "backtest_zero_slip_pct", 0.0);
    base.fee_per_lot =
        backtest_cfg_num(cfg, "backtest_fee_per_lot", 0.0);
    base.commission_per_lot =
        backtest_cfg_num(cfg, "backtest_commission_per_lot", 0.0);
    if (!base.valid()) return fail("invalid global backtest model");
    models.fallback = base;

    for (const std::uint32_t venue : venue_ids) {
        if (venue == 0 || models.venues.count(venue) != 0) continue;
        BacktestVenueModel model = base;
        const std::string prefix =
            "backtest.venue" + std::to_string(venue) + ".";
        const double latency = backtest_cfg_num(
            cfg, prefix + "latency_ms", -1.0);
        if (latency >= 0.0) {
            model.open_latency_ms = latency;
            model.close_latency_ms = latency;
        }
        model.open_latency_ms = backtest_cfg_num(
            cfg, prefix + "open_latency_ms", model.open_latency_ms);
        model.close_latency_ms = backtest_cfg_num(
            cfg, prefix + "close_latency_ms", model.close_latency_ms);
        const double slip_override = backtest_cfg_num(
            cfg, prefix + "slippage_points", -1.0);
        if (slip_override >= 0.0)
            model.slippage_points = slip_override;
        model.max_slippage_points = backtest_cfg_num(
            cfg, prefix + "max_slippage_points",
            slip_override >= 0.0 ? model.slippage_points
                                 : model.max_slippage_points);
        model.zero_slip_pct = backtest_cfg_num(
            cfg, prefix + "zero_slip_pct", model.zero_slip_pct);
        model.fee_per_lot = backtest_cfg_num(
            cfg, prefix + "fee_per_lot", model.fee_per_lot);
        model.commission_per_lot = backtest_cfg_num(
            cfg, prefix + "commission_per_lot",
            model.commission_per_lot);
        if (!model.valid())
            return fail("invalid backtest model for venue " +
                        std::to_string(venue));
        models.venues[venue] = model;
    }

    *out = models;
    return true;
}

} // namespace hft
