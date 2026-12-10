// hft_backtest - offline research backtester for the engine's strategy set.
//
// Usage:
//   hft_backtest <config.json> <file_or_dir> [file_or_dir ...]
//                [--open-ms N] [--close-ms N] [--max-slip N]
//                [--zero-slip-pct N]
//
// The optional overrides apply to every venue after the config model is
// loaded (what-if runs from the UI Backtester workspace); the effective
// values are written to backtest_summary.json.
//
// Inputs:
//   .tfx       plain TFW1 TickWriter archive (16-byte header, 64-byte records)
//   .ticks     S20 TraceRecorder per-provider trace (HFTTICK1 header)
//   directory  every *.tfx and *.ticks in it, name order
// Provider traces share the host receive clock, so when at least one HFTTICK1
// file is present the merged stream is sorted by receive_ns. Pure TFW1 input
// keeps append-in-argument-order semantics (sessions).
//
// Strategies:
//   one-leg    momentum, meanrev
//   pair       twoleg cross-broker spread, S15 oneleghidden, S14 multileg
//              spread. A pair is one synthetic position: both legs are sent
//              at the signal tick and each fills on its own venue after
//              backtest_latency_ms. Exits mirror the live engine
//              (combined_gap leg arming + target, at_mean, tpsl).
//
// Outputs:
//   state/reports/backtest_trades.csv   per-leg round trip, one row per close
//   state/reports/backtest_summary.json aggregate + per-symbol + sources
#include "hft/backtest_model.hpp"
#include "hft/config.hpp"
#include "hft/ml_backend.hpp"
#include "hft/ml_strategy.hpp"
#include "hft/pair_scorer.hpp"
#include "hft/position.hpp"
#include "hft/risk.hpp"
#include "hft/risk_metrics.hpp"
#include "hft/strategy.hpp"
#include "hft/trace_replay.hpp"
#include "hft/types.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

using namespace hft;

namespace {

enum class ModeKind : std::uint8_t {
    Single = 0,
    TwoLeg = 1,
    Hidden = 2,
    Multi = 3
};

const char* side_name(Side side) noexcept {
    return side == Side::Buy ? "BUY" : "SELL";
}

double cfg_num(const AppConfig& cfg, const std::string& key, double def) {
    return lookup_num(cfg.raw, key, def);
}

std::string cfg_str(const AppConfig& cfg, const std::string& key,
                    const std::string& def) {
    return lookup_str(cfg.raw, key, def);
}

bool parse_venue_text(const std::string& text, std::uint32_t& out) noexcept {
    if (text.empty()) return false;
    std::uint32_t value = 0;
    const char* first = text.data();
    const char* last = text.data() + text.size();
    const auto res = std::from_chars(first, last, value);
    if (res.ec != std::errc() || res.ptr != last || value == 0) return false;
    out = value;
    return true;
}

bool parse_venue_csv(const std::string& csv,
                     std::vector<std::uint32_t>& out,
                     std::string& error,
                     const char* what) {
    out.clear();
    for (const std::string& item : split_list(csv)) {
        std::uint32_t venue = 0;
        if (!parse_venue_text(item, venue)) {
            error = std::string(what) + " item '" + item +
                    "' is not a venue id";
            return false;
        }
        if (std::find(out.begin(), out.end(), venue) != out.end()) {
            error = std::string(what) + " repeats venue " +
                    std::to_string(venue);
            return false;
        }
        out.push_back(venue);
    }
    return true;
}

bool parse_multipliers(const std::string& csv,
                       std::size_t expected,
                       std::vector<double>& out,
                       std::string& error) {
    out.clear();
    for (const std::string& item : split_list(csv)) {
        char* end = nullptr;
        const double value = std::strtod(item.c_str(), &end);
        if (end == nullptr || *end != '\0' || !std::isfinite(value) ||
            value <= 0.0 || value > 1.0e6) {
            error = "multileg_multipliers item '" + item +
                    "' must be finite, > 0 and <= 1000000";
            return false;
        }
        out.push_back(value);
    }
    if (!out.empty() && out.size() != 1 && out.size() != expected) {
        error = "multileg_multipliers needs 1 or " +
                std::to_string(expected) + " values";
        return false;
    }
    return true;
}

std::int64_t i64_from(double value, std::int64_t def = 0) noexcept {
    if (!std::isfinite(value)) return def;
    if (value > 9.0e15) return 9000000000000000LL;
    if (value < -9.0e15) return -9000000000000000LL;
    return static_cast<std::int64_t>(std::llround(value));
}

bool finite_positive(double value) noexcept {
    return std::isfinite(value) && value > 0.0;
}

struct ClosedTrade {
    double pnl = 0.0;
    double fees = 0.0;
    double net = 0.0;
    std::int64_t points = 0;
};

struct EquityLedger {
    double running = 0.0;
    double peak = 0.0;
    double max_drawdown = 0.0;
    std::vector<double> trade_net;

    void note_trade(double net) { trade_net.push_back(net); }
    void close_group(double net) {
        running += net;
        if (running > peak) peak = running;
        const double drawdown = peak - running;
        if (drawdown > max_drawdown) max_drawdown = drawdown;
    }
};

struct SymbolStats {
    std::uint64_t trades = 0;
    std::uint64_t wins = 0;
    std::uint64_t pairs = 0;
    std::int64_t sum_points = 0;
    double gross = 0.0;
    double fees = 0.0;
};

struct Leg {
    explicit Leg(double contract_size) : keeper(contract_size) {}
    Leg(const Leg&) = delete;
    Leg& operator=(const Leg&) = delete;
    Leg(Leg&&) noexcept = default;
    Leg& operator=(Leg&&) noexcept = default;

    std::string name;
    std::uint32_t venue = 0;
    PositionKeeper keeper;
    std::unique_ptr<RiskManager> risk;
    Lots lot = 1;
    std::int64_t tp_pts = 0;
    std::int64_t sl_pts = 0;

    bool open = false;
    Side side = Side::Buy;
    Lots lots = 0;
    Px entry_px = 0;
    Nanos entry_ts = 0;

    bool pending = false;
    Nanos due = 0;
    Side pending_side = Side::Buy;
    Lots pending_lots = 0;
    Px pending_ref = 0;

    Nanos exit_due = 0;      // S21: provider close latency, 0 = no exit due
    std::string exit_reason;
};

struct Runner {
    Runner() = default;
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;
    Runner(Runner&&) noexcept = default;
    Runner& operator=(Runner&&) noexcept = default;

    ModeKind mode = ModeKind::Single;
    std::string label;
    std::string type;
    std::string exit_mode = "tpsl";
    std::unique_ptr<IStrategy> strat;
    TwoLegSpreadStrategy* two_leg = nullptr;
    OneLegHiddenStrategy* hidden_strat = nullptr;
    MultiLegSpreadStrategy* multi_leg = nullptr;
    std::vector<Leg> legs;

    bool pair_pending = false;
    bool pair_locked = false;
    bool pair_opened = false;
    bool pair_armed = false;
    bool hidden_released = false;
    Nanos hidden_delay_ns = 0;
    Nanos release_due = 0;
    Nanos entry_ts = 0;
    Nanos orphan_deadline = 0;
    Px entry_gap = 0;
    int pair_kind = 0;
    std::uint32_t long_venue = 0;
    std::uint32_t short_venue = 0;

    std::int64_t combined_target = 0;
    std::int64_t exit_dev = 0;
    std::int64_t arm_tp_pts = 3000;
    std::int64_t arm_sl_pts = 3000;
    double pair_tp_money = 0.0;
    double pair_sl_money = 0.0;

    // C: cross-venue ML gate — backtest parity with live. When ml_gate_on, the
    // loop scores the two legs (from sym.quotes) and forwards a verdict before
    // on_tick, identically to main.cpp. Default off.
    bool              ml_gate_on = false;
    hft::MlModel      ml_gate_model;
    hft::PairScorerState ml_scorer;
    std::uint32_t     ml_legb_venue = 0;
    std::uint64_t     ml_vetoes = 0;
    std::uint64_t     ml_allows = 0;
};

struct SymCtx {
    SymCtx() = default;
    SymCtx(const SymCtx&) = delete;
    SymCtx& operator=(const SymCtx&) = delete;
    SymCtx(SymCtx&&) noexcept = default;
    SymCtx& operator=(SymCtx&&) noexcept = default;

    std::string symbol;
    std::string mode;
    Px point_px = 1000;
    double contract = 100000.0;
    std::map<std::uint32_t, TickData> quotes;
    std::vector<Runner> runners;
    SymbolStats stats;
};

struct Sim {
    std::uint64_t next_order = 0;
    BacktestModels models{};
    std::uint64_t slip_rng = 1;
    Nanos orphan_timeout_ns = 0;
    RiskLimits limits{};
    std::FILE* csv = nullptr;
    EquityLedger ledger;
};

static_assert(std::is_move_constructible_v<Leg>, "Leg must move");
static_assert(std::is_move_constructible_v<Runner>, "Runner must move");
static_assert(std::is_move_constructible_v<SymCtx>, "SymCtx must move");

Px slip_px(const SymCtx& sym, Sim& sim, std::uint32_t venue_id) {
    const BacktestVenueModel& model = sim.models.for_venue(venue_id);
    const std::int64_t points =
        backtest_draw_slippage(model, sim.slip_rng);
    return static_cast<Px>(points) * sym.point_px;
}

const TickData* quote_for(const SymCtx& sym, std::uint32_t venue) {
    const auto it = sym.quotes.find(venue);
    return it == sym.quotes.end() ? nullptr : &it->second;
}

Px mark_for(const Leg& leg, const TickData& quote) noexcept {
    return leg.side == Side::Buy ? quote.bid : quote.ask;
}

Px entry_fill_for(Side side, const TickData& quote, Px slip) noexcept {
    const Px max_px = std::numeric_limits<Px>::max();
    if (side == Side::Buy) {
        if (quote.ask <= 0 || slip < 0 || quote.ask > max_px - slip) return 0;
        return quote.ask + slip;
    }
    if (quote.bid <= 0 || slip < 0 || quote.bid <= slip) return 0;
    return quote.bid - slip;
}

Px exit_fill_for(Side side, const TickData& quote, Px slip) noexcept {
    const Side closing_side = side == Side::Buy ? Side::Sell : Side::Buy;
    return entry_fill_for(closing_side, quote, slip);
}

std::int64_t points_for(Side side, Px entry, Px close, Px point) noexcept {
    if (entry <= 0 || close <= 0 || point <= 0) return 0;
    const Px diff = side == Side::Buy ? close - entry : entry - close;
    return diff / point;
}

bool hit_tpsl(Side side, Px entry, Px mark, Px point,
              std::int64_t tp, std::int64_t sl) noexcept {
    const std::int64_t pts = points_for(side, entry, mark, point);
    return pts >= tp || pts <= -sl;
}

int count_open_legs(const SymCtx& sym) {
    int count = 0;
    for (const Runner& run : sym.runners)
        for (const Leg& leg : run.legs)
            if (leg.open) ++count;
    return count;
}

bool build_symbols(const AppConfig& cfg, const RiskLimits& limits,
                   std::vector<SymCtx>& symbols, std::string& error) {
    symbols.clear();
    const std::vector<std::string> names = split_list(cfg.symbols);
    if (names.empty()) {
        error = "symbols list is empty";
        return false;
    }
    symbols.reserve(names.size());

    for (const std::string& nm : names) {
        if (nm.size() > sizeof(TickData::symbol)) {
            error = "symbol '" + nm + "' is too long";
            return false;
        }

        const double point = cfg_num(cfg, nm + ".point", cfg.point);
        const double scaled_point = point * 1e8;
        if (!finite_positive(point) || !std::isfinite(scaled_point) ||
            scaled_point < 1.0 || scaled_point > 9.0e18) {
            error = nm + ".point must be a positive 1e-8 unit";
            return false;
        }

        const double contract =
            cfg_num(cfg, nm + ".contract_size", 100000.0);
        if (!finite_positive(contract)) {
            error = nm + ".contract_size must be > 0";
            return false;
        }

        const double lot_raw = cfg_num(cfg, nm + ".lot", cfg.lot);
        const double lot_scaled = lot_raw * static_cast<double>(LOT_SCALE);
        if (!finite_positive(lot_raw) || !std::isfinite(lot_scaled) ||
            lot_scaled < 1.0 || lot_scaled > 9.0e15) {
            error = nm + ".lot must be a positive micro-lot multiple";
            return false;
        }

        const double tp_raw =
            cfg_num(cfg, nm + ".tp_points", cfg.tp_points);
        const double sl_raw =
            cfg_num(cfg, nm + ".sl_points", cfg.sl_points);
        if (!std::isfinite(tp_raw) || !std::isfinite(sl_raw) ||
            tp_raw < 0.0 || sl_raw < 0.0 || tp_raw > 9.0e15 ||
            sl_raw > 9.0e15) {
            error = nm + " tp_points/sl_points must be >= 0";
            return false;
        }
        const double arm_tp_raw =
            cfg_num(cfg, nm + ".leg_tp_points", 3000.0);
        const double arm_sl_raw =
            cfg_num(cfg, nm + ".leg_sl_points", 3000.0);
        if (!std::isfinite(arm_tp_raw) || !std::isfinite(arm_sl_raw) ||
            arm_tp_raw < 0.0 || arm_sl_raw < 0.0 ||
            arm_tp_raw > 9.0e15 || arm_sl_raw > 9.0e15) {
            error = nm + " leg_tp_points/leg_sl_points must be >= 0";
            return false;
        }

        const double gap_raw =
            cfg_num(cfg, nm + ".min_gap_points", cfg.min_gap_points);
        const double spread_raw =
            cfg_num(cfg, nm + ".max_spread_points", limits.max_spread_points);
        if (!std::isfinite(gap_raw) || gap_raw < 0.0 ||
            !std::isfinite(spread_raw) || spread_raw < 0.0) {
            error = nm + " min_gap_points/max_spread_points must be >= 0";
            return false;
        }

        const std::string engines_text =
            cfg_str(cfg, nm + ".engines", cfg.strategy);
        const std::vector<std::string> engines = split_list(engines_text);
        if (engines.empty()) {
            error = nm + ".engines is empty";
            return false;
        }

        std::vector<std::uint32_t> engine_venues;
        std::string venue_error;
        if (!parse_venue_csv(
                cfg_str(cfg, nm + ".engine_venues", ""), engine_venues,
                venue_error, "engine_venues")) {
            error = nm + "." + venue_error;
            return false;
        }
        if (!engine_venues.empty() &&
            engine_venues.size() != engines.size()) {
            error = nm + ".engines and engine_venues have different sizes";
            return false;
        }

        std::size_t hidden_count = 0;
        std::size_t twoleg_count = 0;
        for (const std::string& type : engines) {
            if (type == "hidden") ++hidden_count;
            if (type == "twoleg") ++twoleg_count;
        }

        const std::string mult_text =
            cfg_str(cfg, nm + ".multileg_venues",
                    cfg_str(cfg, "multileg_venues", ""));
        std::vector<std::uint32_t> mult_venues;
        if (!mult_text.empty()) {
            if (!parse_venue_csv(mult_text, mult_venues, venue_error,
                                 "multileg_venues")) {
                error = nm + "." + venue_error;
                return false;
            }
        }

        SymCtx sym;
        sym.symbol = nm;
        sym.point_px = static_cast<Px>(std::llround(scaled_point));
        sym.contract = contract;
        const Lots lot =
            static_cast<Lots>(std::llround(lot_scaled));
        const std::int64_t tp_pts = i64_from(tp_raw);
        const std::int64_t sl_pts = i64_from(sl_raw);
        const std::int64_t gap_pts = i64_from(gap_raw);
        const std::int64_t spread_pts = i64_from(spread_raw);
        const std::int64_t arm_tp_pts = i64_from(arm_tp_raw);
        const std::int64_t arm_sl_pts = i64_from(arm_sl_raw);

        if (hidden_count > 0) {
            if (engines.size() != 2 || hidden_count != 2 ||
                !mult_venues.empty()) {
                error = nm + ".hidden needs exactly two hidden engines and "
                        "no multileg_venues";
                return false;
            }
            if (limits.max_open_positions < 2) {
                error = "hidden pair needs max_open_positions >= 2";
                return false;
            }
            std::uint32_t fast_venue = 0;
            std::uint32_t primary_venue = 0;
            std::uint32_t hedge_venue = 0;
            const auto as_venue = [](double value,
                                     std::uint32_t& out) noexcept {
                if (!std::isfinite(value) || value < 1.0 ||
                    value > static_cast<double>(
                                std::numeric_limits<std::uint32_t>::max()) ||
                    std::floor(value) != value)
                    return false;
                out = static_cast<std::uint32_t>(value);
                return out != 0;
            };
            const double fast_raw = cfg_num(
                cfg, nm + ".hidden_fast_venue", cfg.fast_venue_id);
            const double primary_raw = cfg_num(
                cfg, nm + ".hidden_primary_venue", cfg.slow_venue_id);
            const double hedge_raw = cfg_num(
                cfg, nm + ".hidden_hedge_venue", cfg.legb_venue_id);
            if (!as_venue(fast_raw, fast_venue) ||
                !as_venue(primary_raw, primary_venue) ||
                !as_venue(hedge_raw, hedge_venue)) {
                error = nm + " hidden venues must be integer ids";
                return false;
            }
            if (fast_venue == primary_venue ||
                fast_venue == hedge_venue ||
                primary_venue == hedge_venue) {
                error = nm + " hidden venues must be distinct";
                return false;
            }
            if (engine_venues.size() != 2 ||
                std::find(engine_venues.begin(), engine_venues.end(),
                          primary_venue) == engine_venues.end() ||
                std::find(engine_venues.begin(), engine_venues.end(),
                          hedge_venue) == engine_venues.end()) {
                error = nm + ".engine_venues must name the two hidden slow "
                        "venues";
                return false;
            }
            const double release_ms = cfg_num(
                cfg, nm + ".hidden_release_ms",
                cfg_num(cfg, "hidden_release_ms", 1000.0));
            if (!std::isfinite(release_ms) || release_ms < 0.0 ||
                release_ms > 600000.0) {
                error = nm + ".hidden_release_ms must be 0..600000";
                return false;
            }
            sym.point_px = static_cast<Px>(std::llround(scaled_point));
            sym.mode = "hidden";
            Runner runner;
            runner.mode = ModeKind::Hidden;
            runner.type = "hidden";
            runner.label = nm + "/A";
            runner.exit_mode = "tpsl";
            runner.arm_tp_pts = arm_tp_pts;
            runner.arm_sl_pts = arm_sl_pts;
            runner.hidden_delay_ns =
                static_cast<Nanos>(std::llround(release_ms * 1e6));
            auto strat = std::make_unique<OneLegHiddenStrategy>(
                fast_venue, primary_venue, hedge_venue,
                std::make_shared<HiddenPairState>(), nm.c_str(),
                sym.point_px, gap_pts, spread_pts, lot);
            runner.hidden_strat = strat.get();
            runner.strat = std::move(strat);
            runner.legs.emplace_back(contract);
            runner.legs.back().name = "primary";
            runner.legs.back().venue = primary_venue;
            runner.legs.back().lot = lot;
            runner.legs.back().tp_pts = tp_pts;
            runner.legs.back().sl_pts = sl_pts;
            runner.legs.back().risk = std::make_unique<RiskManager>(limits.for_symbol(nm));
            runner.legs.emplace_back(contract);
            runner.legs.back().name = "hedge";
            runner.legs.back().venue = hedge_venue;
            runner.legs.back().lot = lot;
            runner.legs.back().tp_pts = tp_pts;
            runner.legs.back().sl_pts = sl_pts;
            runner.legs.back().risk = std::make_unique<RiskManager>(limits.for_symbol(nm));
            std::printf(
                "backtest: %-10s type=oneleghidden fast=v%u primary=v%u "
                "hedge=v%u point_px=%lld lot=%lld trigger=%lld spread=%lld "
                "legTP=%lld legSL=%lld release=%.0fms\n",
                nm.c_str(), fast_venue, primary_venue, hedge_venue,
                static_cast<long long>(sym.point_px),
                static_cast<long long>(lot),
                static_cast<long long>(gap_pts),
                static_cast<long long>(spread_pts),
                static_cast<long long>(arm_tp_pts),
                static_cast<long long>(arm_sl_pts), release_ms);
            sym.runners.push_back(std::move(runner));
            symbols.push_back(std::move(sym));
            continue;
        }

        if (!mult_venues.empty()) {
            if (engines.size() != mult_venues.size() ||
                twoleg_count != engines.size()) {
                error = nm + ".engines needs one twoleg entry per "
                        "multileg venue";
                return false;
            }
            for (const std::uint32_t venue : engine_venues) {
                if (std::find(mult_venues.begin(), mult_venues.end(),
                              venue) == mult_venues.end()) {
                    error = nm + ".engine_venues venue " +
                            std::to_string(venue) +
                            " is not in multileg_venues";
                    return false;
                }
            }
            if (limits.max_open_positions < 2) {
                error = "multileg pair needs max_open_positions >= 2";
                return false;
            }
            std::vector<double> mults;
            if (!parse_multipliers(
                    cfg_str(cfg, nm + ".multileg_multipliers",
                            cfg_str(cfg, "multileg_multipliers", "")),
                    mult_venues.size(), mults, venue_error)) {
                error = nm + "." + venue_error;
                return false;
            }
            const double confirm_ms = cfg_num(
                cfg, nm + ".multileg_confirm_ms",
                cfg_num(cfg, "multileg_confirm_ms", 0.0));
            if (!std::isfinite(confirm_ms) || confirm_ms < 0.0 ||
                confirm_ms > 600000.0) {
                error = nm + ".multileg_confirm_ms must be 0..600000";
                return false;
            }
            Runner runner;
            runner.mode = ModeKind::Multi;
            runner.type = "twoleg";
            runner.label = nm + "/A";
            runner.exit_mode =
                cfg_str(cfg, nm + ".exit_mode", "combined_gap");
            if (runner.exit_mode != "combined_gap" &&
                runner.exit_mode != "at_mean" &&
                runner.exit_mode != "tpsl") {
                error = nm + ".exit_mode must be combined_gap, at_mean or tpsl";
                return false;
            }
            runner.combined_target = i64_from(
                cfg_num(cfg, nm + ".combined_target_points", 30.0));
            runner.exit_dev = i64_from(
                cfg_num(cfg, nm + ".exit_dev_points", 5.0));
            runner.arm_tp_pts = arm_tp_pts;
            runner.arm_sl_pts = arm_sl_pts;
            runner.pair_tp_money =
                cfg_num(cfg, nm + ".pair_tp_money", 0.0);
            runner.pair_sl_money =
                cfg_num(cfg, nm + ".pair_sl_money", 0.0);
            if (runner.combined_target < 0 || runner.exit_dev < 0 ||
                !std::isfinite(runner.pair_tp_money) ||
                runner.pair_tp_money < 0.0 ||
                !std::isfinite(runner.pair_sl_money) ||
                runner.pair_sl_money < 0.0) {
                error = nm + " pair targets/money limits must be >= 0";
                return false;
            }
            std::vector<MultiLegVenueSpec> specs;
            specs.reserve(mult_venues.size());
            for (std::size_t i = 0; i < mult_venues.size(); ++i) {
                const double mult = mults.empty()
                                        ? 1.0
                                        : (mults.size() == 1 ? mults[0]
                                                             : mults[i]);
                specs.push_back({mult_venues[i], mult});
            }
            auto book = std::make_shared<MultiLegPairBook>();
            auto strat = std::make_unique<MultiLegSpreadStrategy>(
                specs, book, nm.c_str(), sym.point_px, gap_pts, spread_pts,
                lot, static_cast<Nanos>(std::llround(confirm_ms * 1e6)));
            runner.multi_leg = strat.get();
            runner.strat = std::move(strat);
            for (const std::uint32_t venue : mult_venues) {
                runner.legs.emplace_back(contract);
                Leg& leg = runner.legs.back();
                leg.name = "V" + std::to_string(venue);
                leg.venue = venue;
                leg.lot = lot;
                leg.tp_pts = tp_pts;
                leg.sl_pts = sl_pts;
                leg.risk = std::make_unique<RiskManager>(limits.for_symbol(nm));
            }
            std::printf(
                "backtest: %-10s type=multileg venues=",
                nm.c_str());
            for (std::size_t i = 0; i < mult_venues.size(); ++i)
                std::printf("%s%u", i == 0 ? "" : ",", mult_venues[i]);
            std::printf(
                " point_px=%lld lot=%lld gap=%lld spread=%lld exit=%s "
                "target=%lld legTP=%lld legSL=%lld confirm=%.0fms\n",
                static_cast<long long>(sym.point_px),
                static_cast<long long>(lot),
                static_cast<long long>(gap_pts),
                static_cast<long long>(spread_pts),
                runner.exit_mode.c_str(),
                static_cast<long long>(runner.combined_target),
                static_cast<long long>(arm_tp_pts),
                static_cast<long long>(arm_sl_pts), confirm_ms);
            sym.mode = "multileg";
            sym.runners.push_back(std::move(runner));
            symbols.push_back(std::move(sym));
            continue;
        }

        if (twoleg_count > 0) {
            if (engines.size() != 2 || twoleg_count != 2 ||
                engine_venues.size() != 2) {
                error = nm + " twoleg needs engines=twoleg,twoleg and "
                        "engine_venues=2,3";
                return false;
            }
            if (engine_venues[0] == engine_venues[1]) {
                error = nm + " twoleg venues must be distinct";
                return false;
            }
            if (limits.max_open_positions < 2) {
                error = "twoleg pair needs max_open_positions >= 2";
                return false;
            }
            Runner runner;
            runner.mode = ModeKind::TwoLeg;
            runner.type = "twoleg";
            runner.label = nm + "/A";
            runner.exit_mode =
                cfg_str(cfg, nm + ".exit_mode", "combined_gap");
            if (runner.exit_mode != "combined_gap" &&
                runner.exit_mode != "at_mean" &&
                runner.exit_mode != "tpsl") {
                error = nm + ".exit_mode must be combined_gap, at_mean or tpsl";
                return false;
            }
            runner.combined_target = i64_from(
                cfg_num(cfg, nm + ".combined_target_points", 30.0));
            runner.exit_dev = i64_from(
                cfg_num(cfg, nm + ".exit_dev_points", 5.0));
            runner.arm_tp_pts = arm_tp_pts;
            runner.arm_sl_pts = arm_sl_pts;
            runner.pair_tp_money =
                cfg_num(cfg, nm + ".pair_tp_money", 0.0);
            runner.pair_sl_money =
                cfg_num(cfg, nm + ".pair_sl_money", 0.0);
            if (runner.combined_target < 0 || runner.exit_dev < 0 ||
                !std::isfinite(runner.pair_tp_money) ||
                runner.pair_tp_money < 0.0 ||
                !std::isfinite(runner.pair_sl_money) ||
                runner.pair_sl_money < 0.0) {
                error = nm + " pair targets/money limits must be >= 0";
                return false;
            }
            const double confirm_ms =
                cfg_num(cfg, nm + ".pair_confirm_ms", 0.0);
            if (!std::isfinite(confirm_ms) || confirm_ms < 0.0 ||
                confirm_ms > 600000.0) {
                error = nm + ".pair_confirm_ms must be 0..600000";
                return false;
            }
            auto strat = std::make_unique<TwoLegSpreadStrategy>(
                engine_venues[0], engine_venues[1], nm.c_str(),
                sym.point_px, gap_pts, spread_pts, lot,
                static_cast<Nanos>(std::llround(confirm_ms * 1e6)));
            runner.two_leg = strat.get();
            runner.strat = std::move(strat);
            // C: optional ML gate (parity with live). Load <SYM>.ml_gate_model;
            // require layout="pair" (11 weights) or refuse the gate.
            {
                const std::string gate_path =
                    cfg_str(cfg, nm + ".ml_gate_model", "");
                if (!gate_path.empty()) {
                    OnnxStatus gonnx{};
                    runner.ml_gate_model = load_model(gate_path, &gonnx);
                    if (runner.ml_gate_model.valid() &&
                        runner.ml_gate_model.w.size() ==
                            hft::kPairFeatureCount) {
                        runner.ml_gate_on = true;
                        runner.ml_scorer.reset(sym.point_px, 96);
                        runner.ml_legb_venue = engine_venues[1];
                        std::fprintf(stderr,
                                     "backtest: %s twoleg ML gate ON %s\n",
                                     nm.c_str(), gate_path.c_str());
                    } else {
                        std::fprintf(stderr,
                                     "backtest: %s ml_gate_model '%s' invalid "
                                     "or not a pair model; gate OFF\n",
                                     nm.c_str(), gate_path.c_str());
                    }
                }
            }
            for (std::size_t i = 0; i < 2; ++i) {
                runner.legs.emplace_back(contract);
                Leg& leg = runner.legs.back();
                leg.name = i == 0 ? "A" : "B";
                leg.venue = engine_venues[i];
                leg.lot = lot;
                leg.tp_pts = tp_pts;
                leg.sl_pts = sl_pts;
                leg.risk = std::make_unique<RiskManager>(limits.for_symbol(nm));
            }
            std::printf(
                "backtest: %-10s type=twoleg v%u<->v%u point_px=%lld "
                "lot=%lld gap=%lld spread=%lld exit=%s target=%lld "
                "legTP=%lld legSL=%lld confirm=%.0fms moneyTP=%.2f "
                "moneySL=%.2f\n",
                nm.c_str(), engine_venues[0], engine_venues[1],
                static_cast<long long>(sym.point_px),
                static_cast<long long>(lot),
                static_cast<long long>(gap_pts),
                static_cast<long long>(spread_pts),
                runner.exit_mode.c_str(),
                static_cast<long long>(runner.combined_target),
                static_cast<long long>(arm_tp_pts),
                static_cast<long long>(arm_sl_pts), confirm_ms,
                runner.pair_tp_money, runner.pair_sl_money);
            sym.mode = "twoleg";
            sym.runners.push_back(std::move(runner));
            symbols.push_back(std::move(sym));
            continue;
        }

        sym.mode = "single";
        for (std::size_t i = 0; i < engines.size(); ++i) {
            const std::string& type = engines[i];
            const std::uint32_t venue =
                i < engine_venues.size() ? engine_venues[i]
                                         : cfg.slow_venue_id;
            if (venue != cfg.slow_venue_id) {
                error = nm + ".engine_venues has a one-leg venue that is "
                        "not slow_venue_id";
                return false;
            }
            Runner runner;
            runner.mode = ModeKind::Single;
            runner.type = type;
            runner.label = nm + "/" + std::string(
                                     1, static_cast<char>('A' + i));
            runner.exit_mode = "tpsl";
            if (type == "momentum") {
                const int sig_mode = static_cast<int>(std::llround(
                    cfg_num(cfg, nm + ".signal_mode", cfg.signal_mode)));
                const double commission_pts =
                    cfg_num(cfg, nm + ".commission_points",
                            cfg.commission_points);
                runner.strat = std::make_unique<MomentumArbitrageStrategy>(
                    cfg.fast_venue_id, cfg.slow_venue_id, nm.c_str(),
                    sym.point_px, gap_pts, spread_pts, lot, sig_mode,
                    commission_pts);
            } else if (type == "meanrev") {
                const std::int64_t dev_pts = i64_from(
                    cfg_num(cfg, nm + ".entry_dev_points", 30.0));
                const double window_raw =
                    cfg_num(cfg, nm + ".window", 20.0);
                if (dev_pts < 0 || !std::isfinite(window_raw) ||
                    window_raw < 2.0 || window_raw > 100000.0) {
                    error = nm + " meanrev entry_dev_points/window invalid";
                    return false;
                }
                const std::size_t window =
                    static_cast<std::size_t>(std::llround(window_raw));
                runner.strat = std::make_unique<MeanReversionStrategy>(
                    cfg.slow_venue_id, nm.c_str(), sym.point_px, dev_pts,
                    lot, window);
                runner.exit_mode =
                    cfg_str(cfg, nm + ".exit_mode", "at_mean");
                if (runner.exit_mode != "at_mean" &&
                    runner.exit_mode != "tpsl") {
                    error = nm + " meanrev exit_mode must be at_mean or tpsl";
                    return false;
                }
                runner.exit_dev = i64_from(
                    cfg_num(cfg, nm + ".exit_dev_points", 5.0));
                if (runner.exit_dev < 0) {
                    error = nm + ".exit_dev_points must be >= 0";
                    return false;
                }
            } else if (type == "ml_alpha") {
                // M0: ML alpha is backtestable. Load the same model the engine
                // uses (<SYM>.ml_model, default models/<SYM>_linear.json — never
                // another symbol's model) so a trained artefact can be evaluated
                // offline before live. Falls back to the lowercase file too.
                std::string model_path = cfg_str(
                    cfg, nm + ".ml_model", "models/" + nm + "_linear.json");
                if (cfg_str(cfg, nm + ".ml_model", "").empty()) {
                    std::string lower_sym = nm;
                    for (auto& ch : lower_sym)
                        ch = static_cast<char>(std::tolower(
                            static_cast<unsigned char>(ch)));
                    const std::string lower =
                        "models/" + lower_sym + "_linear.json";
                    std::error_code mec;
                    if (!std::filesystem::exists(model_path, mec) &&
                        std::filesystem::exists(lower, mec))
                        model_path = lower;
                }
                OnnxStatus onnx{};
                const MlModel model = load_model(model_path, &onnx);
                if (!model.valid()) {
                    error = nm + " ml_alpha model not loaded: " + model_path;
                    return false;
                }
                if (model.w.size() < 6) {
                    error = nm + " ml_alpha model '" + model_path + "' has " +
                            std::to_string(model.w.size()) +
                            " weights; the 6-feature layout needs >=6 (retrain)";
                    return false;
                }
                const double window_raw = cfg_num(cfg, nm + ".window", 32.0);
                const std::size_t window = static_cast<std::size_t>(
                    window_raw >= 2.0 ? std::llround(window_raw) : 32);
                runner.strat = std::make_unique<MlAlphaStrategy>(
                    cfg.slow_venue_id, nm.c_str(), sym.point_px, model, lot,
                    window);
                runner.exit_mode = "tpsl";
            } else {
                error = nm + " unsupported engine type '" + type + "'";
                return false;
            }
            runner.legs.emplace_back(contract);
            Leg& leg = runner.legs.back();
            leg.name = "single";
            leg.venue = venue;
            leg.lot = lot;
            leg.tp_pts = tp_pts;
            leg.sl_pts = sl_pts;
            leg.risk = std::make_unique<RiskManager>(limits.for_symbol(nm));
            std::printf(
                "backtest: %-10s type=%s point_px=%lld lot=%lld tp=%lld "
                "sl=%lld venue=%u\n",
                nm.c_str(), type.c_str(),
                static_cast<long long>(sym.point_px),
                static_cast<long long>(lot),
                static_cast<long long>(tp_pts),
                static_cast<long long>(sl_pts), venue);
            sym.runners.push_back(std::move(runner));
        }
        symbols.push_back(std::move(sym));
    }
    return true;
}

std::string json_escape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8] = {};
                    std::snprintf(buf, sizeof(buf), "\\u%04x",
                                  static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

void finish_pair_if_flat(SymCtx& sym, Runner& run) {
    if (run.mode == ModeKind::Single) return;
    for (const Leg& leg : run.legs)
        if (leg.open || leg.pending) return;

    run.pair_pending = false;
    if (!run.pair_locked) return;

    if (run.mode == ModeKind::Hidden) {
        if (run.hidden_strat != nullptr) run.hidden_strat->end_pair();
    } else if (run.mode == ModeKind::TwoLeg) {
        if (run.two_leg != nullptr) run.two_leg->end_pair();
    } else if (run.mode == ModeKind::Multi) {
        // S14 book counts two open legs; both engines call end_pair in live.
        if (run.multi_leg != nullptr) {
            run.multi_leg->end_pair();
            run.multi_leg->end_pair();
        }
    }
    if (run.pair_opened) {
        ++sym.stats.pairs;
        run.pair_opened = false;
    }
    run.pair_locked = false;
    run.pair_armed = false;
    run.hidden_released = false;
    run.release_due = 0;
    run.entry_gap = 0;
    run.orphan_deadline = 0;
}

std::optional<ClosedTrade> close_leg(SymCtx& sym, const Runner& run, Leg& leg,
                                     Nanos exit_ts, const char* reason,
                                     Sim& sim) {
    if (!leg.open) return std::nullopt;
    const TickData* quote = quote_for(sym, leg.venue);
    if (quote == nullptr) return std::nullopt;
    const Px exit_px = exit_fill_for(
        leg.side, *quote, slip_px(sym, sim, leg.venue));
    if (exit_px <= 0) return std::nullopt;

    const double realized_before = leg.keeper.realized_pnl();
    const auto order_id = ++sim.next_order;
    leg.keeper.register_order(order_id, /*is_exit=*/true,
                              leg.side == Side::Buy ? Side::Sell : Side::Buy,
                              leg.lots, exit_px);
    ExecutionReport rep{};
    rep.client_order_id = order_id;
    std::snprintf(rep.status, sizeof(rep.status), "FILLED");
    rep.filled_qty = leg.lots;
    rep.avg_price = exit_px;
    rep.done_ns = exit_ts;
    rep.cumulative = false;
    leg.keeper.on_report(rep);

    ClosedTrade trade{};
    trade.pnl = leg.keeper.realized_pnl() - realized_before;
    trade.fees =
        sim.models.for_venue(leg.venue).round_trip_cost_per_lot() *
        (static_cast<double>(leg.lots) / 100.0);
    trade.net = trade.pnl - trade.fees;
    trade.points = points_for(leg.side, leg.entry_px, exit_px,
                              sym.point_px);

    sym.stats.trades++;
    if (trade.net > 0.0) ++sym.stats.wins;
    sym.stats.sum_points += trade.points;
    sym.stats.gross += trade.pnl;
    sym.stats.fees += trade.fees;
    sim.ledger.note_trade(trade.net);
    if (sim.csv != nullptr) {
        std::fprintf(
            sim.csv,
            "%lld,%lld,%s,%s,%lld,%lld,%lld,%lld,%.8f,%.8f,%.8f,%u,%s,%s,%s\n",
            static_cast<long long>(leg.entry_ts),
            static_cast<long long>(exit_ts), sym.symbol.c_str(),
            side_name(leg.side), static_cast<long long>(leg.lots),
            static_cast<long long>(leg.entry_px),
            static_cast<long long>(exit_px),
            static_cast<long long>(trade.points), trade.pnl, trade.fees,
            trade.net, leg.venue, run.label.c_str(), leg.name.c_str(), reason);
    }
    std::printf(
        "CLOSE %-10s %-8s leg=%-7s v%u %s %s pts=%lld pnl=%.2f "
        "fees=%.2f net=%.2f why=%s\n",
        sym.symbol.c_str(), run.label.c_str(), leg.name.c_str(),
        leg.venue, side_name(leg.side), lots_to_string(leg.lots).c_str(),
        static_cast<long long>(trade.points), trade.pnl, trade.fees,
        trade.net, reason);

    leg.open = false;
    leg.lots = 0;
    leg.entry_px = 0;
    leg.entry_ts = 0;
    leg.exit_due = 0;
    leg.exit_reason.clear();
    return trade;
}

bool try_close_open_legs(SymCtx& sym, Runner& run, Nanos exit_ts,
                         const char* reason, Sim& sim) {
    double group_net = 0.0;
    bool deferred = false;
    for (Leg& leg : run.legs) {
        if (!leg.open) continue;
        if (leg.exit_due == 0) {
            const BacktestVenueModel& model =
                sim.models.for_venue(leg.venue);
            const Nanos latency =
                reason != nullptr && std::strcmp(reason, "orphan") == 0
                    ? 0
                    : model.close_latency_ns();
            leg.exit_due = exit_ts + latency;
            leg.exit_reason = reason != nullptr ? reason : "exit";
        }
        if (leg.exit_due > exit_ts) {
            deferred = true;
            continue;
        }
        const std::string why = leg.exit_reason;
        const auto trade = close_leg(sym, run, leg, exit_ts,
                                     why.c_str(), sim);
        if (trade) group_net += trade->net;
        else deferred = true;
    }
    sim.ledger.close_group(group_net);
    finish_pair_if_flat(sym, run);
    return !deferred;
}

bool fill_due_exit(SymCtx& sym, Runner& run, Leg& leg,
                   const TickData& tick, Sim& sim) {
    if (!leg.open || leg.exit_due == 0 ||
        tick.venue_id != leg.venue ||
        tick.receive_ts_ns < leg.exit_due)
        return false;
    const std::string why = leg.exit_reason.empty()
        ? std::string("exit") : leg.exit_reason;
    const auto trade = close_leg(sym, run, leg, tick.receive_ts_ns,
                                 why.c_str(), sim);
    if (!trade) return false;
    sim.ledger.close_group(trade->net);
    if (run.mode == ModeKind::Hidden && why == "hidden_release") {
        run.hidden_released = true;
        run.release_due = 0;
        if (run.hidden_strat != nullptr) run.hidden_strat->release_hedge();
        std::printf(
            "HIDDEN release [%s] hedge closed; primary stays as tpsl\n",
            sym.symbol.c_str());
    }
    finish_pair_if_flat(sym, run);
    return true;
}

bool all_legs_open(const Runner& run) {
    for (const Leg& leg : run.legs)
        if (!leg.open) return false;
    return !run.legs.empty();
}

void lock_pair(SymCtx& sym, Runner& run, Nanos fill_ts) {
    if (run.pair_locked) return;
    run.pair_locked = true;
    run.pair_opened = true;
    run.pair_pending = false;
    run.pair_armed = false;

    if (run.mode == ModeKind::TwoLeg && run.two_leg != nullptr) {
        run.two_leg->begin_pair(run.pair_kind, run.entry_gap);
    } else if (run.mode == ModeKind::Hidden && run.hidden_strat != nullptr) {
        run.hidden_strat->begin_pair(run.entry_gap);
        run.release_due = fill_ts + run.hidden_delay_ns;
    } else if (run.mode == ModeKind::Multi && run.multi_leg != nullptr) {
        run.multi_leg->begin_pair_venues(run.entry_gap, run.long_venue,
                                         run.short_venue);
    }
    const std::int64_t gap_points =
        sym.point_px > 0
            ? run.entry_gap / static_cast<Px>(sym.point_px)
            : 0;
    std::printf("PAIR  locked [%s] gap=%lldpt legs=%zu\n",
                sym.symbol.c_str(),
                static_cast<long long>(gap_points), run.legs.size());
}

void fill_pending(SymCtx& sym, Runner& run, Leg& leg,
                  const TickData& tick, Sim& sim) {
    if (!leg.pending || tick.venue_id != leg.venue ||
        tick.receive_ts_ns < leg.due)
        return;
    if (tick.bid <= 0 || tick.ask <= 0 || tick.ask < tick.bid) return;

    const Px fill_px =
        entry_fill_for(leg.pending_side, tick,
                       slip_px(sym, sim, leg.venue));
    if (fill_px <= 0) return;

    const auto order_id = ++sim.next_order;
    leg.keeper.register_order(order_id, /*is_exit=*/false,
                              leg.pending_side, leg.pending_lots, fill_px);
    ExecutionReport rep{};
    rep.client_order_id = order_id;
    std::snprintf(rep.status, sizeof(rep.status), "FILLED");
    rep.filled_qty = leg.pending_lots;
    rep.avg_price = fill_px;
    rep.done_ns = tick.receive_ts_ns;
    rep.cumulative = false;
    leg.keeper.on_report(rep);

    leg.open = true;
    leg.side = leg.pending_side;
    leg.lots = leg.pending_lots;
    leg.entry_px = fill_px;
    leg.entry_ts = tick.receive_ts_ns;
    leg.pending = false;
    leg.pending_lots = 0;
    leg.pending_ref = 0;
    leg.due = 0;

    std::printf("FILL  [%s] %-8s leg=%-7s v%u %s %s @ %s\n",
                sym.symbol.c_str(), run.label.c_str(), leg.name.c_str(),
                leg.venue, side_name(leg.side),
                lots_to_string(leg.lots).c_str(),
                px_to_string(fill_px).c_str());
}

bool pair_legs_open(const Runner& run) {
    bool long_open = false;
    bool short_open = false;
    for (const Leg& leg : run.legs) {
        if (leg.venue == run.long_venue && leg.open) long_open = true;
        if (leg.venue == run.short_venue && leg.open) short_open = true;
    }
    return long_open && short_open;
}

void accept_signal(SymCtx& sym, Runner& run, const Signal& sig,
                   Nanos signal_ts, Sim& sim) {
    if (sig.qty <= 0) return;

    double total_realized = 0.0;
    for (const Runner& other : sym.runners)
        for (const Leg& leg : other.legs)
            total_realized += leg.keeper.realized_pnl();
    if (total_realized < -sim.limits.max_daily_loss) {
        std::printf("SKIP  [%s] max daily loss breached\n",
                    run.label.c_str());
        return;
    }
    const double notional_cap = sim.limits.max_notional_for(sym.symbol);
    if (notional_cap > 0.0 &&
        !hft::CreditLimit::allow(
            hft::CreditLimit::notional(sig.qty, sym.contract,
                                       sig.reference_price),
            notional_cap)) {
        std::printf("SKIP  [%s] order notional exceeds symbol cap\n",
                    run.label.c_str());
        return;
    }

    if (run.mode == ModeKind::Single) {
        Leg& leg = run.legs[0];
        if (leg.open || leg.pending || sig.venue_id != leg.venue) return;
        if (count_open_legs(sym) >= sim.limits.max_open_positions) return;
        if (!leg.risk->validate(sig, leg.keeper.net_lots(),
                               leg.keeper.realized_pnl(), signal_ts))
            return;

        leg.pending = true;
        leg.due = signal_ts +
                  sim.models.for_venue(leg.venue).open_latency_ns();
        leg.pending_side = sig.side;
        leg.pending_lots = sig.qty;
        leg.pending_ref = sig.reference_price;
        run.orphan_deadline =
            sim.orphan_timeout_ns != 0
                ? signal_ts + sim.orphan_timeout_ns
                : 0;
        std::printf("SIGNAL %-10s %-8s %s qty=%s ref=%s edge=%.1fpt\n",
                    sym.symbol.c_str(), run.label.c_str(),
                    side_name(sig.side), lots_to_string(sig.qty).c_str(),
                    px_to_string(sig.reference_price).c_str(),
                    sig.edge_points);
        return;
    }

    if (run.pair_pending || run.pair_locked) return;
    for (const Leg& leg : run.legs)
        if (leg.open || leg.pending) return;

    int first = -1;
    for (std::size_t i = 0; i < run.legs.size(); ++i)
        if (run.legs[i].venue == sig.venue_id) {
            first = static_cast<int>(i);
            break;
        }
    if (first < 0) return;

    int second = -1;
    Px gap = 0;
    int kind = 0;
    if (run.mode == ModeKind::TwoLeg) {
        if (run.two_leg == nullptr) return;
        gap = run.two_leg->pair_entry_gap();
        kind = run.two_leg->pair_kind();
        second = 1 - first;
    } else if (run.mode == ModeKind::Hidden) {
        if (run.hidden_strat == nullptr || first != 0) return;
        gap = run.hidden_strat->pair_entry_gap();
        kind = 2;
        second = 1;
    } else if (run.mode == ModeKind::Multi) {
        if (run.multi_leg == nullptr || sig.hedge_venue_id == 0) return;
        for (std::size_t i = 0; i < run.legs.size(); ++i)
            if (run.legs[i].venue == sig.hedge_venue_id) {
                second = static_cast<int>(i);
                break;
            }
        if (second < 0 || second == first) return;
        gap = run.multi_leg->pair_entry_gap();
        kind = 0;
    }
    if (second < 0 || gap <= 0) return;

    Signal mirror = sig;
    mirror.venue_id = run.legs[second].venue;
    mirror.side = sig.side == Side::Buy ? Side::Sell : Side::Buy;
    mirror.hedge_venue_id = 0;
    if (const TickData* quote = quote_for(sym, mirror.venue_id)) {
        const Px ref = mirror.side == Side::Buy ? quote->ask : quote->bid;
        if (ref > 0) mirror.reference_price = ref;
    }

    Leg& first_leg = run.legs[first];
    Leg& second_leg = run.legs[second];
    if (!first_leg.risk->check(sig, first_leg.keeper.net_lots(),
                              first_leg.keeper.realized_pnl(), signal_ts))
        return;
    if (!second_leg.risk->check(mirror, second_leg.keeper.net_lots(),
                               second_leg.keeper.realized_pnl(), signal_ts))
        return;
    first_leg.risk->record_accept(signal_ts);
    second_leg.risk->record_accept(signal_ts);

    first_leg.pending = true;
    first_leg.due = signal_ts +
                    sim.models.for_venue(first_leg.venue).open_latency_ns();
    first_leg.pending_side = sig.side;
    first_leg.pending_lots = sig.qty;
    first_leg.pending_ref = sig.reference_price;
    second_leg.pending = true;
    second_leg.due = signal_ts +
                     sim.models.for_venue(second_leg.venue).open_latency_ns();
    second_leg.pending_side = mirror.side;
    second_leg.pending_lots = mirror.qty;
    second_leg.pending_ref = mirror.reference_price;

    run.pair_pending = true;
    run.entry_ts = signal_ts;
    run.orphan_deadline =
        sim.orphan_timeout_ns != 0
            ? signal_ts + sim.orphan_timeout_ns
            : 0;
    run.entry_gap = gap;
    run.pair_kind = kind;
    run.long_venue = first_leg.venue;
    run.short_venue = second_leg.venue;
    const std::int64_t gap_points =
        sym.point_px > 0 ? gap / static_cast<Px>(sym.point_px) : 0;
    std::printf(
        "SIGNAL %-10s %-8s PAIR %s v%u ref=%s | %s v%u ref=%s gap=%lldpt\n",
        sym.symbol.c_str(), run.label.c_str(), side_name(sig.side),
        first_leg.venue, px_to_string(sig.reference_price).c_str(),
        side_name(mirror.side), second_leg.venue,
        px_to_string(mirror.reference_price).c_str(),
        static_cast<long long>(gap_points));
}

void process_fills(SymCtx& sym, Runner& run, const TickData& tick,
                   Sim& sim) {
    for (Leg& leg : run.legs)
        fill_due_exit(sym, run, leg, tick, sim);
    for (Leg& leg : run.legs) {
        if (!leg.pending) continue;
        fill_pending(sym, run, leg, tick, sim);
    }
    if (run.mode == ModeKind::Single || run.pair_locked ||
        run.long_venue == 0 || run.short_venue == 0)
        return;
    if (pair_legs_open(run)) lock_pair(sym, run, tick.receive_ts_ns);
}

void process_timeouts(SymCtx& sym, Runner& run, const TickData& tick,
                      Sim& sim) {
    if (sim.orphan_timeout_ns == 0 || run.orphan_deadline == 0 ||
        tick.receive_ts_ns <= run.orphan_deadline)
        return;

    if (run.mode == ModeKind::Single) {
        Leg& leg = run.legs[0];
        if (leg.pending) {
            leg.pending = false;
            leg.pending_lots = 0;
            leg.pending_ref = 0;
            leg.due = 0;
            std::printf("CANCEL [%s] %-8s entry never filled\n",
                        sym.symbol.c_str(), run.label.c_str());
        }
        run.orphan_deadline = 0;
        return;
    }

    if (run.pair_locked || !run.pair_pending) return;
    bool had_open = false;
    for (const Leg& leg : run.legs)
        if (leg.open) had_open = true;
    if (had_open && !try_close_open_legs(sym, run, tick.receive_ts_ns,
                                         "orphan", sim)) {
        run.orphan_deadline =
            tick.receive_ts_ns + static_cast<Nanos>(1000000000LL);
        return;
    }
    for (Leg& leg : run.legs) {
        leg.pending = false;
        leg.pending_lots = 0;
        leg.pending_ref = 0;
        leg.due = 0;
    }
    run.pair_pending = false;
    run.entry_gap = 0;
    run.long_venue = 0;
    run.short_venue = 0;
    run.orphan_deadline = 0;
    if (run.mode == ModeKind::Hidden && run.hidden_strat != nullptr)
        run.hidden_strat->end_pair();
    std::printf("TIMEOUT [%s] %-8s unfinished hedge reverted\n",
                sym.symbol.c_str(), run.label.c_str());
}

void process_exits(SymCtx& sym, Runner& run, const TickData& tick,
                   Sim& sim) {
    if (run.mode == ModeKind::Single) {
        Leg& leg = run.legs[0];
        if (!leg.open || leg.exit_due != 0 ||
            tick.venue_id != leg.venue ||
            tick.receive_ts_ns <= leg.entry_ts)
            return;
        bool exit_now = false;
        const char* reason = nullptr;
        if (run.exit_mode == "at_mean") {
            const std::int64_t dev = i64_from(run.strat->dev_metric());
            if (dev <= run.exit_dev && dev >= -run.exit_dev) {
                exit_now = true;
                reason = "at_mean";
            }
        } else {
            const Px mark = mark_for(leg, tick);
            const std::int64_t actual =
                points_for(leg.side, leg.entry_px, mark, sym.point_px);
            if (actual >= leg.tp_pts) {
                exit_now = true;
                reason = "tp";
            } else if (actual <= -leg.sl_pts) {
                exit_now = true;
                reason = "sl";
            }
        }
        if (!exit_now) return;
        leg.exit_due = tick.receive_ts_ns +
                       sim.models.for_venue(leg.venue).close_latency_ns();
        leg.exit_reason = reason;
        fill_due_exit(sym, run, leg, tick, sim);
        return;
    }

    if (!run.pair_locked) return;
    Nanos latest_entry = 0;
    for (const Leg& leg : run.legs) {
        if (!leg.open) continue;
        if (leg.entry_ts > latest_entry) latest_entry = leg.entry_ts;
    }
    if (tick.receive_ts_ns <= latest_entry) return;

    if (run.mode == ModeKind::Hidden) {
        Leg& primary = run.legs[0];
        Leg& hedge = run.legs[1];
        if (!run.hidden_released) {
            if (!primary.open || !hedge.open) return;
            if (tick.venue_id != hedge.venue || run.release_due == 0 ||
                tick.receive_ts_ns < run.release_due)
                return;
            if (hedge.exit_due == 0) {
                hedge.exit_due = tick.receive_ts_ns +
                    sim.models.for_venue(hedge.venue).close_latency_ns();
                hedge.exit_reason = "hidden_release";
            }
            fill_due_exit(sym, run, hedge, tick, sim);
            return;
        }
        if (!primary.open || tick.venue_id != primary.venue) return;
        const Px mark = mark_for(primary, tick);
        if (hit_tpsl(primary.side, primary.entry_px, mark, sym.point_px,
                     primary.tp_pts, primary.sl_pts)) {
            try_close_open_legs(
                sym, run, tick.receive_ts_ns,
                points_for(primary.side, primary.entry_px, mark,
                           sym.point_px) >= primary.tp_pts
                    ? "tp" : "sl",
                sim);
        }
        return;
    }

    if (!pair_legs_open(run)) return;
    if (tick.venue_id != run.long_venue &&
        tick.venue_id != run.short_venue)
        return;

    if (run.pair_tp_money > 0.0 || run.pair_sl_money > 0.0) {
        double pnl = 0.0;
        bool have_marks = true;
        for (const Leg& leg : run.legs) {
            if (!leg.open) continue;
            const TickData* quote = quote_for(sym, leg.venue);
            const Px mark = quote != nullptr ? mark_for(leg, *quote) : 0;
            if (mark <= 0) {
                have_marks = false;
                break;
            }
            pnl += leg.keeper.unrealized_pnl(mark);
        }
        if (have_marks) {
            const PairMoneyExit hit = pair_money_exit(
                pnl, run.pair_tp_money, run.pair_sl_money);
            if (hit != PairMoneyExit::None) {
                const char* reason =
                    hit == PairMoneyExit::StopLoss ? "pair_money_sl"
                                                   : "pair_money_tp";
                std::printf("PAIR  [%s] money %s pnl=%.2f tp=%.2f "
                            "sl=%.2f\n",
                            sym.symbol.c_str(),
                            hit == PairMoneyExit::StopLoss ? "SL" : "TP",
                            pnl, run.pair_tp_money, run.pair_sl_money);
                try_close_open_legs(sym, run, tick.receive_ts_ns, reason,
                                    sim);
                return;
            }
        }
    }

    if (run.exit_mode == "at_mean") {
        const std::int64_t dev = i64_from(run.strat->dev_metric());
        if (dev <= run.exit_dev && dev >= -run.exit_dev)
            try_close_open_legs(sym, run, tick.receive_ts_ns, "at_mean", sim);
        return;
    }

    const Leg* current = nullptr;
    for (const Leg& leg : run.legs)
        if (leg.open && leg.venue == tick.venue_id) current = &leg;
    if (current == nullptr) return;
    const Px mark = mark_for(*current, tick);
    const std::int64_t pts = points_for(
        current->side, current->entry_px, mark, sym.point_px);

    if (run.exit_mode == "combined_gap") {
        if (pts >= run.arm_tp_pts || pts <= -run.arm_sl_pts)
            run.pair_armed = true;
        if (run.pair_armed) {
            const std::int64_t combined =
                i64_from(run.strat->dev_metric());
            if (combined >= run.combined_target)
                try_close_open_legs(sym, run, tick.receive_ts_ns,
                                    "combined", sim);
        }
        return;
    }

    if (pts >= current->tp_pts) {
        try_close_open_legs(sym, run, tick.receive_ts_ns, "tp", sim);
    } else if (pts <= -current->sl_pts) {
        try_close_open_legs(sym, run, tick.receive_ts_ns, "sl", sim);
    }
}

double sharpe_per_trade(const std::vector<double>& net) {
    if (net.size() < 2) return 0.0;
    double mean = 0.0;
    for (const double v : net) mean += v;
    mean /= static_cast<double>(net.size());
    double variance = 0.0;
    for (const double v : net)
        variance += (v - mean) * (v - mean);
    variance /= static_cast<double>(net.size() - 1);
    if (!(variance > 0.0)) return 0.0;
    const double sd = std::sqrt(variance);
    return mean / sd * std::sqrt(static_cast<double>(net.size()));
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::printf(
            "usage: hft_backtest <config.json> <file_or_dir> "
            "[file_or_dir ...]\n");
        std::printf(
            "  input: .tfx (TFW1), S20 provider .ticks, or a directory "
            "containing them\n");
        std::printf(
            "  overrides: --open-ms N --close-ms N --max-slip N "
            "--zero-slip-pct N\n");
        return 2;
    }

    // UI-P1 Backtester workspace: optional execution-model overrides for
    // what-if runs. They apply to every venue after the config is loaded;
    // the report still records the effective model. Parsing is deliberately
    // strict so a typo never becomes a silent zero.
    double ov_open_ms = -1.0;
    double ov_close_ms = -1.0;
    double ov_max_slip = -1.0;
    double ov_zero_slip = -1.0;
    bool   ov_open_set = false;
    bool   ov_close_set = false;
    bool   ov_max_set = false;
    bool   ov_zero_set = false;
    bool   ov_any = false;
    std::vector<std::string> inputs;
    const auto ov_bad = [](const char* what, int i) {
        std::printf("backtest: bad value for %s at argument %d\n", what,
                    i);
    };
    for (int i = 2; i < argc; ++i) {
        const char* a = argv[i];
        double* dst = nullptr;
        bool* dst_set = nullptr;
        const char* what = nullptr;
        if (std::strcmp(a, "--open-ms") == 0) {
            dst = &ov_open_ms;
            dst_set = &ov_open_set;
            what = "--open-ms";
        } else if (std::strcmp(a, "--close-ms") == 0) {
            dst = &ov_close_ms;
            dst_set = &ov_close_set;
            what = "--close-ms";
        } else if (std::strcmp(a, "--max-slip") == 0) {
            dst = &ov_max_slip;
            dst_set = &ov_max_set;
            what = "--max-slip";
        } else if (std::strcmp(a, "--zero-slip-pct") == 0) {
            dst = &ov_zero_slip;
            dst_set = &ov_zero_set;
            what = "--zero-slip-pct";
        }
        if (what != nullptr) {
            if (i + 1 >= argc) {
                ov_bad(what, i);
                return 2;
            }
            char* end = nullptr;
            const double v = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0' || !std::isfinite(v)) {
                ov_bad(what, i);
                return 2;
            }
            *dst = v;
            if (dst_set != nullptr) *dst_set = true;
            ov_any = true;
            continue;
        }
        if (a[0] == '-' && a[1] == '-') {
            std::printf("backtest: unknown option %s\n", a);
            return 2;
        }
        inputs.emplace_back(a);
    }
    if (inputs.empty()) {
        std::printf("backtest: no tick input\n");
        return 2;
    }
    if (ov_open_set && (ov_open_ms < 0.0 || ov_open_ms > 3600000.0)) {
        std::printf("backtest: --open-ms must be 0..3600000\n");
        return 2;
    }
    if (ov_close_set && (ov_close_ms < 0.0 || ov_close_ms > 3600000.0)) {
        std::printf("backtest: --close-ms must be 0..3600000\n");
        return 2;
    }
    if (ov_max_set && (ov_max_slip < 0.0 || ov_max_slip > 9.0e15)) {
        std::printf("backtest: --max-slip must be 0..9e15\n");
        return 2;
    }
    if (ov_zero_set && (ov_zero_slip < 0.0 || ov_zero_slip > 100.0)) {
        std::printf("backtest: --zero-slip-pct must be 0..100\n");
        return 2;
    }

    bool cfg_loaded = false;
    const AppConfig cfg = load_app_config(argv[1], &cfg_loaded);
    if (!cfg_loaded) {
        std::printf("backtest: cannot load config %s\n", argv[1]);
        return 2;
    }
    const std::filesystem::path cfg_path(argv[1]);
    RiskLimits limits{};
    const std::filesystem::path guard_path =
        (cfg_path.parent_path().empty()
             ? std::filesystem::path("risk_guard.ini")
             : cfg_path.parent_path() / "risk_guard.ini");
    if (std::filesystem::exists(guard_path)) {
        std::string guard_error;
        std::size_t applied = 0;
        if (!apply_risk_guard_file(guard_path.string(),
                                   split_list(cfg.symbols), limits, &applied,
                                   &guard_error)) {
            std::fprintf(stderr, "risk guard: %s: %s\n",
                         guard_path.string().c_str(), guard_error.c_str());
            return 2;
        }
    }

    const double latency_ms =
        cfg_num(cfg, "backtest_latency_ms", 150.0);
    const double slippage_raw =
        cfg_num(cfg, "backtest_slippage_points", 2.0);
    const double fee_per_lot =
        cfg_num(cfg, "backtest_fee_per_lot", 0.0);
    const double max_ticks_raw =
        cfg_num(cfg, "backtest_max_ticks", 0.0);
    const double orphan_ms =
        cfg_num(cfg, "backtest_orphan_timeout_ms", 5000.0);

    if (!std::isfinite(latency_ms) || latency_ms < 0.0 ||
        latency_ms > 3600000.0) {
        std::printf("backtest: backtest_latency_ms must be 0..3600000\n");
        return 2;
    }
    if (!std::isfinite(slippage_raw) || slippage_raw < 0.0 ||
        slippage_raw > 9.0e15) {
        std::printf("backtest: backtest_slippage_points must be >= 0\n");
        return 2;
    }
    if (!std::isfinite(fee_per_lot) || fee_per_lot < 0.0) {
        std::printf("backtest: backtest_fee_per_lot must be >= 0\n");
        return 2;
    }
    if (!std::isfinite(max_ticks_raw) || max_ticks_raw < 0.0 ||
        max_ticks_raw > 1.0e9) {
        std::printf("backtest: backtest_max_ticks must be 0..1000000000\n");
        return 2;
    }
    if (!std::isfinite(orphan_ms) || orphan_ms < 0.0 ||
        orphan_ms > 600000.0) {
        std::printf(
            "backtest: backtest_orphan_timeout_ms must be 0..600000\n");
        return 2;
    }

    std::vector<SymCtx> symbols;
    std::string build_error;
    if (!build_symbols(cfg, limits, symbols, build_error)) {
        std::printf("backtest: %s\n", build_error.c_str());
        return 2;
    }

    Sim sim;
    std::vector<std::uint32_t> model_venues;
    for (const SymCtx& sym : symbols)
        for (const Runner& run : sym.runners)
            for (const Leg& leg : run.legs)
                if (leg.venue != 0 &&
                    std::find(model_venues.begin(), model_venues.end(),
                              leg.venue) == model_venues.end())
                    model_venues.push_back(leg.venue);

    std::string model_error;
    if (!load_backtest_models(cfg, model_venues, &sim.models,
                               &model_error)) {
        std::printf("backtest: %s\n", model_error.c_str());
        return 2;
    }
    if (ov_any) {
        const auto apply_model = [&](BacktestVenueModel& model) {
            if (ov_open_set) model.open_latency_ms = ov_open_ms;
            if (ov_close_set) model.close_latency_ms = ov_close_ms;
            if (ov_max_set) model.max_slippage_points = ov_max_slip;
            if (ov_zero_set) model.zero_slip_pct = ov_zero_slip;
            if (model.max_slippage_points < model.slippage_points) {
                std::printf(
                    "backtest: max_slippage_points %.1f < slippage %.1f; "
                    "clamped up\n",
                    model.max_slippage_points, model.slippage_points);
                model.max_slippage_points = model.slippage_points;
            }
        };
        apply_model(sim.models.fallback);
        for (auto& entry : sim.models.venues)
            apply_model(entry.second);
        if (!sim.models.fallback.valid()) {
            std::printf("backtest: execution override rejected by model\n");
            return 2;
        }
        for (const auto& entry : sim.models.venues)
            if (!entry.second.valid()) {
                std::printf(
                    "backtest: execution override rejected at venue %u\n",
                    static_cast<unsigned>(entry.first));
                return 2;
            }
        std::printf(
            "backtest: execution override open=%.1f close=%.1f "
            "max_slip=%.1f zero_slip=%.2f%% (all venues, config "
            "slippage/fees kept)\n",
            sim.models.fallback.open_latency_ms,
            sim.models.fallback.close_latency_ms,
            sim.models.fallback.max_slippage_points,
            sim.models.fallback.zero_slip_pct);
    }
    sim.slip_rng = sim.models.seed;
    sim.orphan_timeout_ns =
        static_cast<Nanos>(std::llround(orphan_ms * 1e6));
    sim.limits = limits;

    std::error_code dir_ec;
    std::filesystem::create_directories("state/reports", dir_ec);
    if (dir_ec) {
        std::printf("backtest: cannot create state/reports: %s\n",
                    dir_ec.message().c_str());
        return 2;
    }
    const char* out_csv = "state/reports/backtest_trades.csv";
    const char* out_json = "state/reports/backtest_summary.json";
    sim.csv = std::fopen(out_csv, "wb");
    if (sim.csv == nullptr) {
        std::printf("backtest: cannot write %s\n", out_csv);
        return 2;
    }
    std::fprintf(sim.csv,
                 "entry_ts,exit_ts,symbol,side,lots,entry_px,exit_px,"
                 "points,pnl,fees,net,venue,engine,leg,reason\n");

    const std::size_t limit =
        max_ticks_raw > 0.0
            ? static_cast<std::size_t>(std::llround(max_ticks_raw))
            : 0;
    std::vector<TickSource> sources;
    std::vector<TickData> ticks;
    std::string load_error;
    if (!load_tick_sources(
            inputs, ticks,
            sources, &load_error, limit)) {
        std::printf("backtest: %s\n", load_error.c_str());
        std::fclose(sim.csv);
        return 2;
    }
    for (const TickSource& source : sources) {
        std::printf(
            "SOURCE %-8s path=%s records=%llu%s\n",
            tick_file_kind_name(source.info.kind), source.path.c_str(),
            static_cast<unsigned long long>(source.info.records),
            source.info.truncated_tail ? " (partial tail ignored)" : "");
    }

    std::uint64_t ticks_seen = 0;
    std::uint64_t bad_ticks = 0;
    std::uint64_t unmatched_ticks = 0;

    for (const TickData& tick : ticks) {
        SymCtx* sym = nullptr;
        for (SymCtx& candidate : symbols) {
            if (symbol_eq(tick.symbol, candidate.symbol.c_str())) {
                sym = &candidate;
                break;
            }
        }
        if (sym == nullptr) {
            ++unmatched_ticks;
            continue;
        }
        if (tick.receive_ts_ns <= 0 || tick.bid <= 0 || tick.ask <= 0 ||
            tick.ask < tick.bid) {
            ++bad_ticks;
            continue;
        }
        ++ticks_seen;
        sym->quotes[tick.venue_id] = tick;

        for (Runner& run : sym->runners)
            process_timeouts(*sym, run, tick, sim);
        for (Runner& run : sym->runners)
            process_fills(*sym, run, tick, sim);
        for (Runner& run : sym->runners)
            process_exits(*sym, run, tick, sim);
        for (Runner& run : sym->runners) {
            // C: cross-venue ML gate (parity with live). Score the two legs
            // from sym->quotes and forward a verdict before the strategy
            // evaluates. Off by default.
            if (run.ml_gate_on && run.two_leg != nullptr) {
                const auto qa = sym->quotes.find(run.legs[0].venue);
                const auto qb = sym->quotes.find(run.ml_legb_venue);
                if (qa != sym->quotes.end() && qb != sym->quotes.end()) {
                    const bool b_changed =
                        tick.venue_id == run.ml_legb_venue;
                    const bool allow = hft::pair_verdict(
                        run.ml_scorer, qa->second.bid, qa->second.ask,
                        qb->second.bid, qb->second.ask, tick.receive_ts_ns,
                        b_changed, run.ml_gate_model);
                    run.two_leg->set_ml_gate(true);
                    run.two_leg->set_ml_verdict(allow);
                    if (allow) ++run.ml_allows; else ++run.ml_vetoes;
                }
            }
            run.strat->on_tick(tick);
            if (auto sig = run.strat->poll_signal())
                accept_signal(*sym, run, *sig, tick.receive_ts_ns, sim);
        }
    }

    std::uint64_t total_trades = 0;
    std::uint64_t total_wins = 0;
    std::uint64_t total_pairs = 0;
    std::int64_t total_points = 0;
    double total_gross = 0.0;
    double total_fees = 0.0;
    std::uint64_t open_positions = 0;
    std::uint64_t pending_entries = 0;
    for (const SymCtx& sym : symbols) {
        total_trades += sym.stats.trades;
        total_wins += sym.stats.wins;
        total_pairs += sym.stats.pairs;
        total_points += sym.stats.sum_points;
        total_gross += sym.stats.gross;
        total_fees += sym.stats.fees;
        for (const Runner& run : sym.runners)
            for (const Leg& leg : run.legs) {
                if (leg.open) ++open_positions;
                if (leg.pending) ++pending_entries;
            }
    }
    const double total_net = total_gross - total_fees;
    const double win_rate =
        total_trades != 0
            ? 100.0 * static_cast<double>(total_wins) /
                  static_cast<double>(total_trades)
            : 0.0;
    const double avg_points =
        total_trades != 0
            ? static_cast<double>(total_points) /
                  static_cast<double>(total_trades)
            : 0.0;
    const double sharpe = sharpe_per_trade(sim.ledger.trade_net);

    std::fflush(sim.csv);
    std::fclose(sim.csv);
    sim.csv = nullptr;

    std::FILE* fj = std::fopen(out_json, "wb");
    if (fj == nullptr) {
        std::printf("backtest: cannot write %s\n", out_json);
        return 2;
    }
    std::fprintf(fj, "{\n");
    std::fprintf(fj, "  \"ticks\": %llu,\n",
                 static_cast<unsigned long long>(ticks_seen));
    std::fprintf(fj, "  \"bad_ticks\": %llu,\n",
                 static_cast<unsigned long long>(bad_ticks));
    std::fprintf(fj, "  \"unmatched_ticks\": %llu,\n",
                 static_cast<unsigned long long>(unmatched_ticks));
    std::fprintf(fj, "  \"sources\": [\n");
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const TickSource& source = sources[i];
        std::fprintf(fj, "    {\"kind\": \"%s\", \"path\": \"%s\", "
                               "\"version\": %u, \"venue\": %u, "
                               "\"records\": %llu, \"truncated_tail\": %s}%s\n",
                     tick_file_kind_name(source.info.kind),
                     json_escape(source.path).c_str(), source.info.version,
                     source.info.venue_id,
                     static_cast<unsigned long long>(source.info.records),
                     source.info.truncated_tail ? "true" : "false",
                     i + 1 < sources.size() ? "," : "");
    }
    std::fprintf(fj, "  ],\n");
    std::fprintf(fj, "  \"trades\": %llu,\n",
                 static_cast<unsigned long long>(total_trades));
    std::fprintf(fj, "  \"pairs\": %llu,\n",
                 static_cast<unsigned long long>(total_pairs));
    std::fprintf(fj, "  \"wins\": %llu,\n",
                 static_cast<unsigned long long>(total_wins));
    std::fprintf(fj, "  \"win_rate_pct\": %.2f,\n", win_rate);
    std::fprintf(fj, "  \"gross_pnl\": %.8f,\n", total_gross);
    std::fprintf(fj, "  \"fees\": %.8f,\n", total_fees);
    std::fprintf(fj, "  \"net_pnl\": %.8f,\n", total_net);
    std::fprintf(fj, "  \"max_drawdown\": %.8f,\n",
                 sim.ledger.max_drawdown);
    std::fprintf(fj, "  \"sharpe_per_trade\": %.6f,\n", sharpe);
    std::fprintf(fj, "  \"avg_points\": %.2f,\n", avg_points);
    std::fprintf(fj, "  \"open_positions\": %llu,\n",
                 static_cast<unsigned long long>(open_positions));
    std::fprintf(fj, "  \"pending_entries\": %llu,\n",
                 static_cast<unsigned long long>(pending_entries));
    std::fprintf(fj, "  \"seed\": %llu,\n",
                 static_cast<unsigned long long>(sim.models.seed));
    std::fprintf(fj, "  \"latency_ms\": %.1f,\n",
                 sim.models.fallback.open_latency_ms);
    std::fprintf(fj, "  \"close_latency_ms\": %.1f,\n",
                 sim.models.fallback.close_latency_ms);
    std::fprintf(fj, "  \"slippage_points\": %.1f,\n",
                 sim.models.fallback.slippage_points);
    std::fprintf(fj, "  \"max_slippage_points\": %.1f,\n",
                 sim.models.fallback.max_slippage_points);
    std::fprintf(fj, "  \"zero_slip_pct\": %.2f,\n",
                 sim.models.fallback.zero_slip_pct);
    std::fprintf(fj, "  \"fee_per_lot\": %.8f,\n",
                 sim.models.fallback.fee_per_lot);
    std::fprintf(fj, "  \"commission_per_lot\": %.8f,\n",
                 sim.models.fallback.commission_per_lot);
    std::fprintf(fj, "  \"orphan_timeout_ms\": %.1f,\n", orphan_ms);
    std::fprintf(fj, "  \"symbols\": [\n");
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        const SymCtx& sym = symbols[i];
        std::fprintf(
            fj,
            "    {\"symbol\": \"%s\", \"mode\": \"%s\", "
            "\"trades\": %llu, \"wins\": %llu, \"pairs\": %llu, "
            "\"sum_points\": %lld, \"gross\": %.8f, \"fees\": %.8f, "
            "\"net\": %.8f}%s\n",
            json_escape(sym.symbol).c_str(), sym.mode.c_str(),
            static_cast<unsigned long long>(sym.stats.trades),
            static_cast<unsigned long long>(sym.stats.wins),
            static_cast<unsigned long long>(sym.stats.pairs),
            static_cast<long long>(sym.stats.sum_points), sym.stats.gross,
            sym.stats.fees, sym.stats.gross - sym.stats.fees,
            i + 1 < symbols.size() ? "," : "");
    }
    std::fprintf(fj, "  ],\n");
    std::fprintf(fj, "  \"providers\": [\n");
    std::size_t provider_i = 0;
    for (const auto& [venue_id, model] : sim.models.venues) {
        std::fprintf(
            fj,
            "    {\"venue\": %u, \"open_latency_ms\": %.1f, "
            "\"close_latency_ms\": %.1f, \"slippage_points\": %.1f, "
            "\"max_slippage_points\": %.1f, \"zero_slip_pct\": %.2f, "
            "\"fee_per_lot\": %.8f, \"commission_per_lot\": %.8f}%s\n",
            static_cast<unsigned>(venue_id), model.open_latency_ms,
            model.close_latency_ms, model.slippage_points,
            model.max_slippage_points, model.zero_slip_pct,
            model.fee_per_lot, model.commission_per_lot,
            ++provider_i < sim.models.venues.size() ? "," : "");
    }
    std::fprintf(fj, "  ]\n");
    std::fprintf(fj, "}\n");
    std::fclose(fj);

    for (const SymCtx& sym : symbols) {
        for (const Runner& run : sym.runners) {
            for (const Leg& leg : run.legs) {
                if (leg.open)
                    std::printf(
                        "WARN  open at end [%s] %s leg=%s side=%s\n",
                        sym.symbol.c_str(), run.label.c_str(),
                        leg.name.c_str(), side_name(leg.side));
                if (leg.pending)
                    std::printf("WARN  pending entry at end [%s] %s "
                                "leg=%s\n",
                                sym.symbol.c_str(), run.label.c_str(),
                                leg.name.c_str());
            }
        }
    }

    std::printf("\n=== BACKTEST SUMMARY ===\n");
    std::printf("ticks=%llu bad=%llu unmatched=%llu trades=%llu pairs=%llu "
                "wins=%llu win_rate=%.1f%%\n",
                static_cast<unsigned long long>(ticks_seen),
                static_cast<unsigned long long>(bad_ticks),
                static_cast<unsigned long long>(unmatched_ticks),
                static_cast<unsigned long long>(total_trades),
                static_cast<unsigned long long>(total_pairs),
                static_cast<unsigned long long>(total_wins), win_rate);
    std::printf("gross=$%.2f fees=$%.2f net=$%.2f maxDD=$%.2f sharpe=%.2f "
                "avg_points=%.2f\n",
                total_gross, total_fees, total_net,
                sim.ledger.max_drawdown, sharpe, avg_points);
    // C: ML gate parity counters (sum over runners). Zero when no gate ran.
    {
        std::uint64_t mv = 0, ma = 0;
        for (const SymCtx& sym : symbols)
            for (const Runner& run : sym.runners) {
                mv += run.ml_vetoes;
                ma += run.ml_allows;
            }
        if (mv || ma)
            std::printf("ml_gate: allows=%llu vetoes=%llu\n",
                        static_cast<unsigned long long>(ma),
                        static_cast<unsigned long long>(mv));
    }
    if (open_positions != 0 || pending_entries != 0)
        std::printf("WARN  %llu open position leg(s) and %llu pending "
                    "entry leg(s) at end (not marked)\n",
                    static_cast<unsigned long long>(open_positions),
                    static_cast<unsigned long long>(pending_entries));
    std::printf("reports: %s , %s\n", out_csv, out_json);
    return ticks_seen != 0 ? 0 : 1;
}
