// hft_mvp — Phase-1 MVP entry point (multi-symbol, A/B strategies).
//
//   [feed thread]   all venue feeds -> parsers -> TickBuffer
//   [main thread]   TickBuffer -> StrategyScheduler (route by symbol)
//                   -> SymbolEngine{IStrategy, keeper, risk} -> RiskManager
//                   -> IOrderVenue (stub | FIX 35=D | cTrader 2106)
//                   -> PositionKeeper per engine (report-driven truth)
//
// A/B groups: "<SYM>.engines": "momentum,meanrev" runs independent books
// per strategy on the same symbol; metrics label them SYMBOL/GROUP.
// Exit modes: "tpsl" (default) or "at_mean" (meanrev reversion exit).
#ifdef _WIN32
#define NOMINMAX 1
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "hft/config.hpp"
#include "hft/config_schema.hpp"
#include "hft/strategy_override_schema.hpp"
#include "hft/economics.hpp"
#include "hft/provider_registry.hpp"
#include "hft/strategy_instance.hpp"
#include "hft/ea_executor.hpp"
#include "hft/ctrader_session.hpp"
#include "hft/execution.hpp"
#include "hft/execution_probe.hpp"
#include "hft/fix_order_session.hpp"
#include "hft/fix_session.hpp"
#include "hft/market_data.hpp"
#include "hft/metrics.hpp"
#include "hft/recovery.hpp"
#include "hft/risk_metrics.hpp"
#include "hft/sor.hpp"
#include "hft/account_fanout.hpp"
#include "hft/compliance.hpp"
#include "hft/algo_executor.hpp"
#include "hft/ml_backend.hpp"
#include "hft/tick_writer.hpp"
#include "hft/trade_guards.hpp"
#include "hft/hold_policy.hpp"
#include "hft/ou_horizon.hpp"
#include "hft/exec_latency.hpp"
#include "hft/cfix_symbols.hpp"
#include "hft/execution_policy.hpp"
#include "hft/position.hpp"
#include "hft/protect.hpp"
#include "hft/risk.hpp"
#include "hft/session_control.hpp"
#include "hft/smart_close.hpp"
#include "hft/scheduler.hpp"
#include "hft/strategy.hpp"
#include "hft/volume.hpp"
#include "hft/trace.hpp"
#include "hft/ml_strategy.hpp"
#include "hft/pair_scorer.hpp"
#include "hft/online_learner.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <optional>
#include <vector>
#include "hft/ui_bridge.hpp"
#include "hft/ui_bridge_v3.hpp"
#include "hft/ui_meta.hpp"
#include "hft/ui_schedule.hpp"
#include "hft/ui_trades.hpp"
#include "hft/ui_symbols.hpp"
#include "hft/connections.hpp"
#include "hft/connection_profiles.hpp"

using namespace hft;

namespace {

class SessionView final : public IMarketDataSource {
public:
    explicit SessionView(IMarketDataSource* inner) : inner_(inner) {}
    std::size_t poll(TickBuffer& sink) override { return inner_->poll(sink); }
private:
    IMarketDataSource* inner_;
};

struct SymbolEngine {
    std::string  name;      // display: "EURUSD/A"
    std::string  symbol;
    // The broker terminal's name for this symbol (e.g. "XAUUSDs"), used when the
    // order goes to an EA venue whose chart/MarketInfo only knows that spelling.
    // Empty = the venue speaks the canonical symbol. Resolved from
    // --wire-a/--wire-b or provider.<id>.symbol_map at startup.
    std::string  wire_symbol;
    std::string  group;
    std::string  stg_type;
    // ML-05: one-time latch so a venue that reports entry fills without a
    // position_id logs "learning disabled" once instead of silently never
    // learning (and instead of spamming once per fill).
    bool         ml_no_posid_warned = false;
    std::string  exit_mode = "tpsl";
    bool         hedge_mirror = false; // twoleg: mirror opposite leg on sibling venue
    bool         stopped = false;      // UI control: stop entries (exits continue)
    bool         paused  = false;      // S3: operator hold, entries off, exits on
    // S3: stable tab identity + per-instance P&L/signal counters. Owned by the
    // process-wide StrategyInstanceRegistry, outlives engine vector growth.
    hft::StrategyInstance* instance = nullptr;
    std::size_t  slot   = 0;
    std::uint32_t trade_venue = 0;               // executor venue this engine trades on
    double        contract_size = 100000.0;      // S14: broker units per 1.00 lot
    // Per-symbol price increment (1e-8 fixed point) and display digits. This
    // must be per-engine: EURUSD (5dp/0.00001) and XAUUSD (2dp/0.01) cannot
    // share one scalar without mis-scaling spread, gap, TP/SL and PnL by
    // orders of magnitude. Resolved from "<SYM>.point" (fallback cfg.point).
    Px            point_px      = 0;
    int           price_digits  = 0;
    double        price_multiplier = 1.0;        // S14: raw px -> synthetic gap unit
    hft::ExecutionPolicy exec_policy;            // S11: magic/comment/fill/ttl
    // S12: last broker contract spec reported by this engine's EA bridge. The
    // spec is per terminal/account, so keep it on the engine, keyed by venue.
    bool          spec_known          = false;
    int           spec_digits         = 0;
    Px            spec_point          = 0;
    Lots          spec_min_lots       = 0;
    Lots          spec_max_lots       = 0;
    Lots          spec_lot_step       = 0;
    int           spec_stops_points   = 0;
    int           spec_freeze_points  = 0;
    std::uint32_t spec_fill_modes     = 0;
    bool          spec_fill_blocked   = false;
    std::vector<std::uint32_t> fresh_venues;     // per-engine staleness gate
    // S16 OneLegMulti: reference providers (FAST + SIGNAL). Any one fresh
    // reference is enough; every execution venue in fresh_venues must be
    // fresh. Empty = legacy behaviour (fresh_venues only).
    std::vector<std::uint32_t> fresh_any_venues;
    // S2: stable provider handles (metadata + quote state), resolved once at
    // startup. The venue integers above stay as wire/routing keys only.
    const hft::Provider* trade_provider = nullptr;
    const hft::Provider* fast_provider  = nullptr;
    std::vector<const hft::Provider*> signal_providers;
    std::unique_ptr<IStrategy> strat;
    PositionKeeper keeper;
    RiskManager    risk;
    std::int64_t   exit_dev = 5;
    // per-ticket position book (hedging accounts: every fill = its own
    // position ticket; closes must target tickets, never netting)
    std::vector<std::pair<std::uint64_t, Lots>> open_pos;    // ticket, volume
    std::vector<std::uint64_t>                  closing_tickets; // sent, awaiting fill
    bool          pair_armed      = false; // a leg met its MaxTP/SL (latch)
    bool          pair_locked     = false; // both hedge legs filled + journaled
    SymbolEngine* pair_partner    = nullptr; // S14: dynamic hedge sibling
    bool          multi_leg       = false; // S14: strategy came from multileg_venues
    // C: cross-venue ML gate (opt-in). When ml_gate_model is valid, the engine
    // scores the two legs each candidate tick and forwards a verdict to the
    // TwoLeg strategy. Default inactive (invalid model = gate never engaged).
    bool             ml_gate_on = false;
    hft::MlModel     ml_gate_model;
    hft::PairScorerState ml_scorer;
    std::uint32_t    ml_legb_venue = 0; // B leg venue for the pair scorer
    // S15 OneLegHidden state (per engine). hidden_hedge is the leg that is
    // closed at hidden_release_ns; hidden_primary is the surviving one.
    bool          hidden_mode     = false;
    bool          hidden_primary  = false;
    bool          hidden_hedge    = false;
    bool          hidden_released = false;
    Nanos         hidden_release_ns = 0;
    std::uint64_t pair_id        = 0;     // R-01: journaled hedge pair id
    Px            last_trade_px   = 0;     // latest close-side px on trade venue
    Nanos         entry_filled_ns = 0;     // close_after_sec timing anchor
    double        entry_latency_ms = 0.0;  // UI-P1 trade journal: entry fill ms
    Nanos         close_allowed_ns = 0;    // MinOrderTime + randomized closure
    Nanos         close_retry_ns   = 0;    // broker rejected a close; pause retry
    Nanos         emergency_resume_ns = 0; // S7: no entries until broker book matches
    // S10: entry slippage accounting. `entry_slip_pts` is the adverse fill
    // vs signal price of the newest fill, `exit_slip_pts` the amount the
    // tpsl/combined target is shifted by (pair = sum of both legs).
    std::int64_t  entry_slip_pts  = 0;
    std::int64_t  entry_edge_pts  = 0;
    std::int64_t  exit_slip_pts   = 0;
    // A3: signal reference price for the newest entry (TP/SL anchor = signal).
    Px            signal_px       = 0;
    bool          smart_close_fired = false;
    std::uint64_t closes          = 0;
    std::uint64_t orders_sent     = 0;
    std::uint64_t signals         = 0;     // strategy signals since start (UI)
    std::int64_t  combined_target = 30;    // gap-narrowing take-profit, points
    std::int64_t  leg_tp          = 3000;  // per-leg max take-profit, points (arms exit)
    std::int64_t  leg_sl          = 3000;  // per-leg max stop-loss, points (arms exit)
    // One-leg tpsl exit bracket, resolved per symbol from
    // "<SYM>.tp_points"/"<SYM>.sl_points" (falling back to the global
    // cfg.tp_points/cfg.sl_points). Kept on the engine so a mixed-asset config
    // gives each symbol its own TP/SL instead of one global scalar.
    std::int64_t  tp_points       = 0;
    std::int64_t  sl_points       = 0;
    // E1: A3/A4 exit knobs resolved per symbol ("<SYM>.*" with global cfg
    // fallback), so a mixed-asset config gives each symbol its own exit band.
    bool          use_close_gap    = false;
    std::int64_t  close_gap_points = 0;
    std::int64_t  close_gap_start_delay_ms = 0;
    // OneLeg gap-convergence exit is measured fast-vs-slow (not PnL-vs-entry).
    // exit_gap_widen_points = gap-based stop: cut when the gap widens by this
    // many points against the position (0 = off).
    std::int64_t  exit_gap_widen_points = 0;
    // Momentum model (OneLeg): entry requires a fast impulse >= entry_points;
    // exit closes when fast momentum reverses by >= exit_points (over window).
    double        momentum_entry_points = 0.0;
    double        momentum_exit_points  = 0.0;
    int           momentum_window_ms    = 1000;
    bool          tp_sl_anchor_signal = false;
    // S8/A1/A2/A4/S10: exit knobs that were historically global. Resolve them
    // per symbol ("<SYM>.*" with global cfg fallback) so OneLeg and TwoLeg
    // engines can use different protection without changing the engine-wide
    // defaults. Values are still validated by the same schema as every other
    // strategy override.
    bool          broker_tp_sl_enabled = false;
    double        broker_tp_pad_points = 0.0;
    double        broker_sl_pad_points = 0.0;
    double        breakeven_points = 0.0;
    double        trailing_points = 0.0;
    double        trailing_step_points = 1.0;
    int           protect_throttle_ms = 250;
    bool          smart_close_enabled = false;
    double        smart_close_slippage_pct = 80.0;
    bool          smart_close_adjust_tpsl = true;
    int           close_after_sec = 0;
    bool          use_exit_spread_gate = false;
    bool          protect_sl_from_hold = true;
    // L3: rolling accepted->deal window + "broker slow" verdict per engine.
    hft::BlankSpotRing blank_ring{64};
    bool          broker_slow_warned = false;
    // S13 PairSpec basket money exit: aggregate unrealized P&L of BOTH hedge
    // legs on the live mark, in account currency. 0 = disabled. TP closes at
    // >= pair_tp_money, SL at <= -pair_sl_money; the SL is the hard floor.
    double        pair_tp_money    = 0.0;
    double        pair_sl_money    = 0.0;
    // S13 slots/grid engine mirror. pair_slots = live pairs allowed for this
    // symbol (the strategy enforces the same cap); pair_slot_dd_x =
    // DrawdownPerSlot in points measured from a slot's peak favorable move
    // (0 = off); a tripped slot latches pair_slot_dd_tripped until restart.
    int           pair_slots       = 1;
    double        pair_slot_dd_x   = 0.0;
    bool          pair_slot_dd_tripped = false;
    bool          position_aware_momentum = false; // momentum position-aware
    void refresh_position_aware_flag() {
        if (auto* mo = dynamic_cast<MomentumArbitrageStrategy*>(strat.get()))
            position_aware_momentum = mo->position_aware();
    }
    struct SlotDDState {                 // DrawdownPerSlot tracker
        std::uint64_t pair_id = 0;
        double        peak_pts = 0.0;
        bool          tripped  = false;
    };
    SlotDDState   pair_slot_state{};
    ExecutionGuard exec_guard;             // own-trades slow-fill pause
    SlippageGuard  slip_guard;             // own-trades excess-slip pause
    HoldPolicy     hold_policy;            // MinOrderTime + random close delay
    std::mt19937_64 rng{0xC0FFEEULL};       // per-engine jitter stream
    SymbolEngine(const RiskLimits& limits, double contract_size_now)
        : contract_size(contract_size_now), keeper(contract_size_now),
          risk(limits) {}
};

// Load the exit/protection knobs that used to be engine-global. The override
// writer emits "<SYM>.<key>" for every symbol; a missing key falls back to the
// global config value. This keeps the existing configs working while allowing
// a OneLeg symbol to enable broker protection without affecting TwoLeg.
void load_per_symbol_exit_knobs(SymbolEngine& e, const AppConfig& cfg,
                                const std::string& prefix) {
    const auto num = [&](const char* key, double fallback) {
        return lookup_num(cfg.raw, prefix + key, fallback);
    };
    const auto flag = [&](const char* key, bool fallback) {
        return num(key, fallback ? 1.0 : 0.0) != 0.0;
    };
    e.broker_tp_sl_enabled =
        flag("broker_tp_sl_enabled", cfg.broker_tp_sl_enabled);
    e.broker_tp_pad_points =
        num("broker_tp_pad_points", cfg.broker_tp_pad_points);
    e.broker_sl_pad_points =
        num("broker_sl_pad_points", cfg.broker_sl_pad_points);
    e.breakeven_points = num("breakeven_points", cfg.breakeven_points);
    e.trailing_points = num("trailing_points", cfg.trailing_points);
    e.trailing_step_points =
        num("trailing_step_points", cfg.trailing_step_points);
    e.protect_throttle_ms = static_cast<int>(std::llround(
        num("protect_throttle_ms", cfg.protect_throttle_ms)));
    e.smart_close_enabled =
        flag("smart_close_enabled", cfg.smart_close_enabled);
    e.smart_close_slippage_pct =
        num("smart_close_slippage_pct", cfg.smart_close_slippage_pct);
    e.smart_close_adjust_tpsl =
        flag("smart_close_adjust_tpsl", cfg.smart_close_adjust_tpsl);
    e.close_after_sec = static_cast<int>(
        std::llround(num("close_after_sec", cfg.close_after_sec)));
    e.use_exit_spread_gate =
        flag("use_exit_spread_gate", cfg.use_exit_spread_gate);
    e.protect_sl_from_hold =
        flag("protect_sl_from_hold", cfg.protect_sl_from_hold);
    // Keep per-symbol configs inside the same ranges the override schema and
    // the global config validator enforce.
    e.broker_tp_pad_points = std::max(0.0, e.broker_tp_pad_points);
    e.broker_sl_pad_points = std::max(0.0, e.broker_sl_pad_points);
    e.breakeven_points = std::max(0.0, e.breakeven_points);
    e.trailing_points = std::max(0.0, e.trailing_points);
    e.trailing_step_points = std::max(0.0, e.trailing_step_points);
    e.protect_throttle_ms = std::clamp(e.protect_throttle_ms, 50, 5000);
    e.smart_close_slippage_pct =
        std::clamp(e.smart_close_slippage_pct, 1.0, 100.0);
    e.close_after_sec = std::max(0, e.close_after_sec);
}

// S15 OneLegHidden: per-symbol two-slow + fast trigger plan. Both slow venues
// get their own engine/strategy object, all sharing pair_state.
struct HiddenPlan {
    std::uint32_t fast_venue    = 0;
    std::uint32_t primary_venue = 0;
    std::uint32_t hedge_venue   = 0;
    Nanos         release_ns    = 0;
    std::shared_ptr<HiddenPairState> state;
};

// S8 broker-side bracket state, keyed by (executor venue, position ticket) so
// two brokers with overlapping ticket numbers can never alias each other.
struct ProtectState {
    SymbolEngine* eng       = nullptr;
    std::uint64_t ticket    = 0;
    Side          side      = Side::Buy;
    Px            entry_px  = 0;
    Px            sl_px     = 0;
    Px            tp_px     = 0;
    Px            best_px   = 0;
    Px            last_req_sl = 0;  // last SL we asked for (broker may clamp)
    Nanos         last_send = 0;
};

// S3: Build one independent, self-contained strategy tab from a saved
// preset. Pair strategies (twoleg / hidden / multileg) share a pair book and a
// sibling handshake, so they are deliberately not instantiated here: cloning
// them would create a second order path on the same hedge.
std::unique_ptr<SymbolEngine> build_preset_engine(
    const hft::InstancePreset& preset, const RiskLimits& limits,
    const AppConfig& cfg, const ProviderRegistry& providers,
    const std::vector<std::string>& configured_symbols, std::size_t slot,
    std::string* error) {
    auto fail = [&](const std::string& text) -> std::unique_ptr<SymbolEngine> {
        if (error != nullptr) *error = text;
        return nullptr;
    };
    if (!preset.can_rebuild_live())
        return fail("strategy '" + preset.strategy + "' shares pair state");
    if (std::find(configured_symbols.begin(), configured_symbols.end(),
                  preset.symbol) == configured_symbols.end())
        return fail("symbol '" + preset.symbol +
                    "' is not in the configured feeders");
    const hft::Provider* trade = providers.find(preset.trade_venue);
    if (trade == nullptr || trade->role() != hft::ProviderRole::Slow ||
        !trade->serves(preset.symbol))
        return fail("trade venue is not a SLOW provider for " + preset.symbol);

    auto e = std::make_unique<SymbolEngine>(
        limits.for_symbol(preset.symbol), preset.contract_size);
    e->symbol      = preset.symbol;
    e->group       = preset.group;
    e->name        = preset.instance;
    e->stg_type    = preset.strategy;
    e->slot        = slot;
    e->trade_venue = preset.trade_venue;
    e->trade_provider = trade;
    e->exit_dev    = preset.exit_dev_points;
    e->exit_mode   = preset.exit_mode;
    load_per_symbol_exit_knobs(*e, cfg, preset.symbol + ".");
    e->tp_points = static_cast<std::int64_t>(std::llround(
        lookup_num(cfg.raw, preset.symbol + ".tp_points", cfg.tp_points)));
    e->sl_points = static_cast<std::int64_t>(std::llround(
        lookup_num(cfg.raw, preset.symbol + ".sl_points", cfg.sl_points)));
    e->point_px    = preset.point_px;
    // Recover display digits from the fixed-point increment (0.00001 -> 5) so
    // a cloned/preset engine keeps the same tick grid as its base.
    e->price_digits = hft::point_px_digits(preset.point_px);
    e->keeper.set_point_px(preset.point_px);
    e->hold_policy.min_hold_ms =
        static_cast<std::int64_t>(std::llround(
            hft::lookup_num(cfg.raw, preset.symbol + ".min_hold_sec",
                            cfg.min_hold_sec) * 1000.0));
    e->hold_policy.jitter_from_ms =
        static_cast<std::int64_t>(std::llround(
            hft::lookup_num(cfg.raw, preset.symbol + ".random_close_from_sec",
                            cfg.random_close_from_sec) * 1000.0));
    e->hold_policy.jitter_to_ms =
        static_cast<std::int64_t>(std::llround(
            hft::lookup_num(cfg.raw, preset.symbol + ".random_close_to_sec",
                            cfg.random_close_to_sec) * 1000.0));
    e->rng.seed(0xC0FFEEULL ^ static_cast<std::uint64_t>(slot));

    const char* sym = preset.symbol.c_str();
    if (preset.strategy == "momentum") {
        const hft::Provider* fast = providers.find(preset.fast_venue);
        if (fast == nullptr || fast->role() != hft::ProviderRole::Fast ||
            !fast->serves(preset.symbol))
            return fail("fast venue is not a FAST provider for " +
                        preset.symbol);
        e->fast_provider = fast;
        auto mo = std::make_unique<MomentumArbitrageStrategy>(
            preset.fast_venue, preset.slow_venue, sym, preset.point_px,
            preset.min_gap_points, preset.max_spread_points, preset.lot,
            preset.signal_mode, preset.commission_points);
        if (preset.microprice) mo->set_microprice(true);
        if (hft::lookup_num(cfg.raw, preset.symbol + ".momentum_position_aware",
                            hft::lookup_num(cfg.raw, "momentum_position_aware",
                                            0.0)) != 0.0)
            mo->set_position_aware(true);
            e->refresh_position_aware_flag();
        if (preset.fast_venues.size() > 1)
            mo->set_fast_venues(preset.fast_venues);
        if (!preset.signal_venues.empty())
            mo->set_signal_venues(preset.signal_venues);
        hft::GapEngineConfig gap_base{}; // momentum filters default OFF (config opt-in)
        hft::GapEngineConfig gap_global{};
        hft::GapEngineConfig gap{};
        std::string gap_error;
        if (!hft::load_gap_engine_config(cfg.raw, std::string(),
                                         gap_base, gap_global,
                                         &gap_error))
            return fail("gap config: " + gap_error);
        if (!hft::load_gap_engine_config(cfg.raw, preset.symbol + ".",
                                         gap_global, gap, &gap_error))
            return fail("gap config: " + gap_error);
        mo->configure_gap(gap);
        e->strat = std::move(mo);
        e->fresh_venues = {preset.fast_venue, preset.trade_venue};
        for (const auto id : preset.fast_venues)
            if (std::find(e->fresh_any_venues.begin(),
                          e->fresh_any_venues.end(), id) ==
                e->fresh_any_venues.end())
                e->fresh_any_venues.push_back(id);
        for (const auto id : preset.signal_venues) {
            if (std::find(e->fresh_any_venues.begin(),
                          e->fresh_any_venues.end(), id) ==
                e->fresh_any_venues.end())
                e->fresh_any_venues.push_back(id);
            const hft::Provider* signal = providers.find(id);
            if (signal != nullptr &&
                signal->role() == hft::ProviderRole::Signal &&
                signal->serves(preset.symbol))
                e->signal_providers.push_back(signal);
        }
        if (e->fresh_any_venues.size() > 1)
            e->fresh_venues = {preset.trade_venue};
    } else if (preset.strategy == "meanrev") {
        e->strat = std::make_unique<MeanReversionStrategy>(
            preset.trade_venue, sym, preset.point_px,
            preset.min_gap_points, preset.lot, preset.window);
        e->fresh_venues = {preset.trade_venue};
    } else if (preset.strategy == "leadlag") {
        const hft::Provider* fast = providers.find(preset.fast_venue);
        if (fast == nullptr || fast->role() != hft::ProviderRole::Fast ||
            !fast->serves(preset.symbol))
            return fail("fast venue is not a FAST provider");
        e->fast_provider = fast;
        e->strat = std::make_unique<LeadLagStrategy>(
            preset.fast_venue, preset.trade_venue, sym, preset.point_px,
            preset.min_gap_points, preset.max_spread_points, preset.lot,
            preset.confirm_ticks);
        e->fresh_venues = {preset.fast_venue, preset.trade_venue};
    } else if (preset.strategy == "leadlag_persistence") {
        if (!cfg.leadlag_persistence_enabled)
            return fail("leadlag_persistence_enabled is not set");
        const hft::Provider* fast = providers.find(preset.fast_venue);
        if (fast == nullptr || fast->role() != hft::ProviderRole::Fast ||
            !fast->serves(preset.symbol))
            return fail("fast venue is not a FAST provider");
        e->fast_provider = fast;
        e->strat = std::make_unique<LeadLagPersistenceStrategy>(
            preset.fast_venue, preset.trade_venue, sym, preset.point_px,
            preset.min_gap_points, preset.max_spread_points, preset.lot,
            preset.persist_prints, preset.persist_window_ms,
            preset.quote_max_age_ms, preset.signal_mode,
            preset.commission_points, preset.slippage_buffer_points,
            preset.lead_decay_points);
        e->fresh_venues = {preset.fast_venue, preset.trade_venue};
        e->exit_mode = "tpsl";
        if (e->close_after_sec <= 0) e->close_after_sec = 60;
    } else if (preset.strategy == "rangefade") {
        e->strat = std::make_unique<RangeFadeStrategy>(
            preset.trade_venue, sym, preset.point_px,
            preset.band_points > 0 ? preset.band_points
                                   : preset.min_gap_points * 2,
            preset.max_spread_points, preset.lot, preset.window);
        e->fresh_venues = {preset.trade_venue};
    } else if (preset.strategy == "microrev") {
        e->strat = std::make_unique<MicropriceReversionStrategy>(
            preset.trade_venue, sym, preset.point_px,
            preset.min_div_points > 0 ? preset.min_div_points
                                      : preset.min_gap_points,
            preset.max_spread_points, preset.lot);
        e->fresh_venues = {preset.trade_venue};
    } else if (preset.strategy == "vwaprev") {
        e->strat = std::make_unique<VwapReversionStrategy>(
            preset.trade_venue, sym, preset.point_px,
            preset.band_points > 0 ? preset.band_points
                                   : preset.min_gap_points * 2,
            preset.max_spread_points, preset.lot);
        e->fresh_venues = {preset.trade_venue};
    } else if (preset.strategy == "imbalance") {
        e->strat = std::make_unique<ImbalanceScalperStrategy>(
            preset.trade_venue, sym, preset.point_px,
            preset.imbalance_threshold, preset.max_spread_points, preset.lot);
        e->fresh_venues = {preset.trade_venue};
    } else if (preset.strategy == "ml_alpha") {
        hft::OnnxStatus onnx{};
        hft::MlModel model = hft::load_model(preset.model_path, &onnx);
        if (!model.valid())
            return fail("cannot load ml_alpha model '" + preset.model_path + "'");
        // M2: fail closed on a model trained for the old feature layout. The
        // scorer pads/truncates to w.size(), so a <6 weight model would map the
        // old x3 (direction) onto the new x3 (7-tick momentum) silently.
        if (model.w.size() < 6)
            return fail("ml_alpha model '" + preset.model_path + "' has " +
                        std::to_string(model.w.size()) +
                        " weights; the 6-feature layout needs >=6 (retrain)");
        e->strat = std::make_unique<MlAlphaStrategy>(
            preset.trade_venue, sym, preset.point_px, model, preset.lot,
            preset.window);
        e->fresh_venues = {preset.trade_venue};
    } else {
        return fail("unsupported preset strategy '" + preset.strategy + "'");
    }

    hft::ExecutionPolicy base{};
    base.open_type = cfg.entry_order_type;
    base.open_offset_points = cfg.entry_limit_offset_points;
    hft::ExecutionPolicy global = base;
    std::string exec_error;
    if (!hft::load_execution_policy(cfg.raw, std::string(), base, global,
                                   &exec_error))
        return fail("exec policy: " + exec_error);
    // Per-symbol entry order type/offset (overrideable), then the exec_open_*
    // refinement on top — mirrors the main engine loop.
    hft::ExecutionPolicy sym_base = global;
    sym_base.open_type = lookup_str(cfg.raw, preset.symbol + ".entry_order_type",
                                    global.open_type);
    sym_base.open_offset_points = lookup_num(
        cfg.raw, preset.symbol + ".entry_limit_offset_points",
        global.open_offset_points);
    if (!hft::load_execution_policy(cfg.raw, preset.symbol + ".", sym_base,
                                    e->exec_policy, &exec_error))
        return fail("exec policy: " + exec_error);

    hft::ExecutionGuardConfig egc{};
    egc.enabled = hft::lookup_num(cfg.raw, preset.symbol + ".exec_guard_enabled",
                                  cfg.exec_guard_enabled ? 1.0 : 0.0) != 0.0;
    egc.threshold_ms = hft::lookup_num(
        cfg.raw, preset.symbol + ".exec_guard_threshold_ms",
        cfg.exec_guard_threshold_ms);
    egc.max_total = static_cast<int>(std::llround(hft::lookup_num(
        cfg.raw, preset.symbol + ".exec_guard_max_total",
        cfg.exec_guard_max_total)));
    egc.max_consecutive = static_cast<int>(std::llround(hft::lookup_num(
        cfg.raw, preset.symbol + ".exec_guard_max_consecutive",
        cfg.exec_guard_max_consecutive)));
    e->exec_guard.configure(egc);
    hft::SlippageGuardConfig sgc{};
    sgc.enabled = hft::lookup_num(cfg.raw, preset.symbol + ".slip_guard_enabled",
                                 cfg.slip_guard_enabled ? 1.0 : 0.0) != 0.0;
    sgc.max_points = hft::lookup_num(cfg.raw,
                                     preset.symbol + ".slip_guard_points",
                                     cfg.slip_guard_points);
    sgc.max_total = static_cast<int>(std::llround(hft::lookup_num(
        cfg.raw, preset.symbol + ".slip_guard_max_total",
        cfg.slip_guard_max_total)));
    sgc.max_consecutive = static_cast<int>(std::llround(hft::lookup_num(
        cfg.raw, preset.symbol + ".slip_guard_max_consecutive",
        cfg.slip_guard_max_consecutive)));
    e->slip_guard.configure(sgc);
    return e;
}


// Executor facade for per-venue order routing (TwoLeg): send_order dispatches
// by the order's venue_id (fallback = the single default venue), poll_report
// drains every member executor in turn. Single-venue setups are unaffected:
// with one member it behaves exactly like the venue itself.
// Hedge pair linkage for PARALLEL execution (ORDER_INTENT semantics): the
// primary and its mirror fire simultaneously; each terminal report resolves
// the pair. One leg filled while its sibling was rejected = an ORPHAN — the
// anti-unhedged rule closes the filled leg immediately.
struct HedgePair {
    std::uint64_t primary_id;              // engine id of the primary leg
    std::uint64_t mirror_id;               // engine id of the mirror (0 = dispatch failed)
    SymbolEngine* prim_eng;
    SymbolEngine* mir_eng;                 // null when dispatch failed
    bool prim_done = false, mir_done = false;
    bool prim_filled = false, mir_filled = false;
    std::uint64_t prim_ticket = 0, mir_ticket = 0; // R-01 position tickets
    Px entry_gap = 0; // frozen when the ORDER_INTENT was sent, not after fills
};

class MultiVenueExecutor final : public IOrderVenue {public:
    void set_fallback(IOrderVenue* v) { fallback_ = v; }
    void add(IOrderVenue* v) {
        if (v == nullptr) return;
        for (IOrderVenue* m : members_)
            if (m == v) return; // dedupe
        members_.push_back(v);
    }

    std::uint64_t send_order(const OrderRequest& o) override {
        const auto it = by_venue_.find(o.venue_id);
        return (it != by_venue_.end() ? it->second : fallback_)->send_order(o);
    }

    void request_symbol_spec(const char* symbol) override {
        for (IOrderVenue* m : members_)
            if (dynamic_cast<EaOrderVenue*>(m) != nullptr)
                m->request_symbol_spec(symbol);
    }

    bool take_symbol_spec(SymbolSpec& out) override {
        for (IOrderVenue* m : members_)
            if (m->take_symbol_spec(out)) return true;
        return false;
    }

    bool query_symbol_spec(const char* symbol,
                           SymbolSpec& out) const override {
        for (IOrderVenue* m : members_)
            if (m->query_symbol_spec(symbol, out)) return true;
        return false;
    }

    std::optional<ExecutionReport> poll_report() override {
        for (IOrderVenue* m : members_) {
            if (auto r = m->poll_report()) return r;
        }
        return std::nullopt;
    }

    bool cancel_order(std::uint64_t id) override {
        bool any = false;
        for (IOrderVenue* m : members_) any = m->cancel_order(id) || any;
        return any;
    }

    bool protect_position(std::uint32_t venue_id, std::uint64_t ticket,
                          Px sl_px, Px tp_px) override {
        const auto it = by_venue_.find(venue_id);
        return (it != by_venue_.end() ? it->second : fallback_)
            ->protect_position(venue_id, ticket, sl_px, tp_px);
    }

    bool take_protect_result(ProtectResult& out) override {
        for (IOrderVenue* m : members_)
            if (m->take_protect_result(out)) return true;
        return false;
    }

    // Broadcast the list request to every EA member; the engine drains one
    // venue answer at a time and keys it by venue_id.
    void request_symbol_list() override {
        for (IOrderVenue* m : members_) m->request_symbol_list();
    }

    bool take_symbol_list(EaSymbolList& out) override {
        for (IOrderVenue* m : members_)
            if (m->take_symbol_list(out)) return true;
        return false;
    }

    // Recovery: one logical symbol can sit on several EAs (TwoLeg
    // broker A + B). Broadcast the request but return a single snapshot only
    // after every auditing member answered; otherwise the first reply would
    // look flat on the sibling and the plan would drop its tickets as stale.
    void request_audit(const char* symbol) override {
        audit_symbol_ = symbol != nullptr ? symbol : "";
        audit_tickets_.clear();
        audit_waiting_.clear();
        audit_active_ = false;
        for (IOrderVenue* m : members_) {
            if (dynamic_cast<EaOrderVenue*>(m) == nullptr) continue;
            m->request_audit(symbol);
            audit_waiting_.push_back(m);
        }
        audit_active_ = !audit_symbol_.empty() && !audit_waiting_.empty();
    }

    bool take_audit(TerminalSnapshot& out) override {
        if (!audit_active_) return false;
        for (auto it = audit_waiting_.begin(); it != audit_waiting_.end();) {
            TerminalSnapshot part{};
            if (!(*it)->take_audit(part)) {
                ++it;
                continue;
            }
            audit_tickets_.insert(audit_tickets_.end(), part.tickets.begin(),
                                 part.tickets.end());
            it = audit_waiting_.erase(it);
        }
        if (!audit_waiting_.empty()) return false;
        out = TerminalSnapshot{};
        out.symbol = audit_symbol_;
        out.tickets = std::move(audit_tickets_);
        out.complete = true;
        out.ts_ns = now_ns();
        audit_symbol_.clear();
        audit_tickets_.clear();
        audit_active_ = false;
        return true;
    }

    void set_route(std::uint32_t venue_id, IOrderVenue* v) {
        by_venue_[venue_id] = v;
    }

private:
    std::unordered_map<std::uint32_t, IOrderVenue*> by_venue_;
    IOrderVenue*                    fallback_ = nullptr;
    std::vector<IOrderVenue*>       members_;
    std::string                     audit_symbol_;
    std::vector<IOrderVenue*>       audit_waiting_;
    std::vector<TerminalTicket>     audit_tickets_;
    bool                            audit_active_ = false;
};

std::string trim_space(std::string s) {
    const auto ws = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (!s.empty() && ws(static_cast<unsigned char>(s.front())))
        s.erase(s.begin());
    while (!s.empty() && ws(static_cast<unsigned char>(s.back())))
        s.pop_back();
    return s;
}

// Resolve the default ml_alpha model path for a symbol: an explicit
// <SYM>.ml_model wins; otherwise models/<SYM>_linear.json, falling back to the
// all-lowercase models/<sym>_linear.json if only that exists (portable to
// case-sensitive filesystems; the tracked EURUSD model is lowercase).
std::string resolve_ml_model_path(const std::string& cfg_text,
                                  const std::string& sym) {
    const std::string key = sym + ".ml_model";
    const std::string upper = "models/" + sym + "_linear.json";
    if (lookup_str(cfg_text, key, "\x01") != "\x01")
        return lookup_str(cfg_text, key, upper);
    std::string lower_sym = sym;
    for (auto& ch : lower_sym)
        ch = static_cast<char>(
            std::tolower(static_cast<unsigned char>(ch)));
    const std::string lower = "models/" + lower_sym + "_linear.json";
    std::error_code ec;
    if (!std::filesystem::exists(upper, ec) &&
        std::filesystem::exists(lower, ec))
        return lower;
    return upper;
}

// S13 PairSpec numeric keys are money/risk floors: an explicit malformed value
// must fail startup, never silently fall back to the lookup_num default (which
// would disable a stop or a confirmation). A missing key still takes `def`.
bool strict_config_number(const std::string& cfg_text, const std::string& key,
                          double def, double& out) {
    const std::string absent = "\x01";
    const std::string value  = lookup_str(cfg_text, key, absent);
    if (value == absent) {
        out = def;
        return true;
    }
    if (value.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const double d = std::strtod(value.c_str(), &end);
    if (end == nullptr || *end != '\0' || errno == ERANGE ||
        !std::isfinite(d))
        return false;
    out = d;
    return true;
}

// Optional per-run strategy overrides from the desktop UI. The file is a flat
// key=value list outside the repo, restricted to an allow-list of strategy
// parameters (never ports, credentials, symbols or risk limits) and validated
// before it can shadow the repo config. UI writes it; engine prepends it so the
// existing first-match flat lookup sees the operator values.
bool apply_strategy_override_file(
    const std::string& path, AppConfig& cfg, const RiskLimits& limits,
    std::size_t* applied,
    std::vector<std::pair<std::string, std::string>>* effective,
    std::string* error) {
    if (applied != nullptr) *applied = 0;
    if (effective != nullptr) effective->clear();
    std::ifstream in(path);
    if (!in) {
        if (error != nullptr) *error = "cannot open " + path;
        return false;
    }

    const std::vector<std::string> symbols =
        split_list(lookup_str(cfg.raw, "symbols", ""));
    if (symbols.empty()) {
        if (error != nullptr) *error = "config has no symbols";
        return false;
    }

    std::map<std::string, std::string> values;
    const auto json_number = [](const std::string& s) {
        if (s.empty()) return false;
        std::size_t i = 0;
        if (s[i] == '-') ++i;
        if (i >= s.size()) return false;
        if (s[i] == '0') {
            ++i;
            if (i < s.size() && s[i] >= '0' && s[i] <= '9') return false;
        } else if (s[i] >= '1' && s[i] <= '9') {
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        } else {
            return false;
        }
        if (i < s.size() && s[i] == '.') {
            ++i;
            const std::size_t digits = i;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
            if (i == digits) return false;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            const std::size_t digits = i;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
            if (i == digits) return false;
        }
        return i == s.size();
    };
    std::string line;
    std::size_t line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (line_no == 1 && line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF)
            line.erase(0, 3);
        line = trim_space(line);
        if (line.empty() || line[0] == '#') continue;

        const std::size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": expected key=value";
            return false;
        }
        const std::string key = trim_space(line.substr(0, eq));
        const std::string val = trim_space(line.substr(eq + 1));
        if (key.empty() || val.empty()) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": empty key or value";
            return false;
        }

        const std::size_t dot = key.rfind('.');
        if (dot == std::string::npos || dot == 0 || dot + 1 >= key.size()) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": expected <SYMBOL>.<parameter>";
            return false;
        }
        const std::string symbol = key.substr(0, dot);
        const std::string field  = key.substr(dot + 1);
        bool safe_symbol = !symbol.empty();
        for (const char c : symbol)
            if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20)
                safe_symbol = false;
        if (!safe_symbol) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": unsupported symbol name";
            return false;
        }
        bool known_symbol = false;
        for (const auto& s : symbols)
            if (s == symbol) known_symbol = true;
        if (!known_symbol) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": symbol not in config: " + symbol;
            return false;
        }

        // M6: membership and bounds come from the single shared schema so the
        // UI writer and this validator cannot drift apart.
        const hft::OverrideField* spec = hft::find_override_field(field);
        if (spec == nullptr) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": parameter not overrideable: " + field;
            return false;
        }
        if (values.count(key) != 0) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": duplicate key: " + key;
            return false;
        }

        if (spec->kind == hft::OverrideKind::Enum) {
            if (!hft::override_enum_allowed(*spec, val)) {
                if (error != nullptr)
                    *error = "line " + std::to_string(line_no) + ": " +
                             spec->name + " is not an allowed value";
                return false;
            }
            values[key] = val;
            continue;
        }

        char* end = nullptr;
        if (!json_number(val)) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": not a JSON number: " + val;
            return false;
        }
        errno = 0;
        const double d = std::strtod(val.c_str(), &end);
        if (end == nullptr || *end != '\0' || errno == ERANGE ||
            !std::isfinite(d)) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": not a finite number: " + val;
            return false;
        }

        if (!hft::override_number_allowed(*spec, d)) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) + ": " + spec->name +
                         " out of range";
            return false;
        }
        // `lot` has extra constraints beyond the schema bounds: a positive
        // 0.01 step and the risk position cap.
        if (field == "lot") {
            const long long micro = std::llround(d * LOT_SCALE);
            const double round_trip =
                static_cast<double>(micro) / static_cast<double>(LOT_SCALE);
            if (micro <= 0 || std::fabs(d - round_trip) > 1e-9) {
                if (error != nullptr) *error = "line " + std::to_string(line_no) +
                    ": lot must be a positive 0.01 step";
                return false;
            }
            const Lots cap =
                limits.for_symbol(symbol).max_position_micro;
            if (cap > 0 && micro > cap) {
                if (error != nullptr) *error = "line " + std::to_string(line_no) +
                    ": lot above risk max_position_micro";
                return false;
            }
        }
        values[key] = val;
    }

    if (values.empty()) {
        if (error != nullptr) *error = "no overrides in " + path;
        return false;
    }

    // Hold-time acting must stay coherent: the randomized close lower bound
    // may not exceed its upper bound after the overrides are applied (checked
    // per symbol so a one-sided override cannot invert the config values).
    const auto effective_num = [&](const std::string& key,
                                   double fallback) {
        const auto it = values.find(key);
        return it == values.end() ? lookup_num(cfg.raw, key, fallback)
                                 : std::stod(it->second);
    };
    for (const auto& s : symbols) {
        const double lo = effective_num(
            s + ".random_close_from_sec", cfg.random_close_from_sec);
        const double hi = effective_num(
            s + ".random_close_to_sec", cfg.random_close_to_sec);
        if (lo > hi) {
            if (error != nullptr)
                *error = s + ": random_close_from_sec above random_close_to_sec";
            return false;
        }
    }

    std::string overlay = "{\n";
    bool first = true;
    for (const auto& [key, value] : values) {
        if (!first) overlay += ",\n";
        first = false;
        overlay += "  \"" + key + "\": ";
        // Enum fields (exit_mode, entry_order_type, ...) are JSON strings;
        // numeric fields are emitted bare. Decide from the shared schema so a
        // new enum never needs a hand-maintained suffix check here.
        const std::size_t dot = key.rfind('.');
        const std::string field =
            dot == std::string::npos ? key : key.substr(dot + 1);
        const hft::OverrideField* spec = hft::find_override_field(field);
        const bool string_field =
            spec != nullptr && spec->kind == hft::OverrideKind::Enum;
        if (string_field)
            overlay += "\"" + value + "\"";
        else
            overlay += value;
    }
    overlay += "\n}\n";
    cfg.raw = overlay + cfg.raw;

    if (applied != nullptr) *applied = values.size();
    if (effective != nullptr)
        for (const auto& [key, value] : values)
            effective->emplace_back(key, value);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    // Parse command-line arguments for config path (supports --config=<path> or --config <path>)
    auto parse_config_arg = [](int argc, char** argv) -> std::optional<std::string> {
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            // Support --config=<path>
            const std::string prefix = "--config=";
            if (arg.find(prefix) == 0) {
                return arg.substr(prefix.length());
            }
            // Support --config <path>
            if (arg == "--config") {
                if (i + 1 < argc) return std::string(argv[++i]);
                return std::string{}; // flag present but value missing
            }
            // Direct path (positional)
            if (arg.find("--") != 0) {
                return arg;
            }
        }
        return std::nullopt; // not found
    };

    // Resolve config path: prefer user override, then locate "config" relative to exe,
    // then fall back to "config" in current directory.
    auto find_config_dir = []() -> std::string {
        std::string exe_dir;
    #ifdef _WIN32
        char exe_path[MAX_PATH];
        if (GetModuleFileNameA(nullptr, exe_path, MAX_PATH)) {
            std::string p = exe_path;
            const auto pos = p.find_last_of("/\\");
            if (pos != std::string::npos) exe_dir = p.substr(0, pos);
        }
    #endif
        if (exe_dir.empty()) return "config";
        // Check ../../config (for exe in Release/ subdir), then ../config, then ./config
        std::string test1 = exe_dir + "/../../config/mvp_config.json";
        std::string test2 = exe_dir + "/../config/mvp_config.json";
        std::string test3 = exe_dir + "/config/mvp_config.json";
        std::ifstream f1(test1);
        if (f1) return exe_dir + "/../../config";
        std::ifstream f2(test2);
        if (f2) return exe_dir + "/../config";
        std::ifstream f3(test3);
        if (f3) return exe_dir + "/config";
        return "config";
    };

    const std::optional<std::string> cfg_arg = parse_config_arg(argc, argv);
    const bool cfg_explicit = cfg_arg.has_value();
    if (cfg_explicit && cfg_arg->empty()) {
        std::printf("error: --config requires a path\n");
        return 2;
    }
    const auto option_value =
        [&](const char* name) -> std::optional<std::string> {
        const std::string prefix = std::string(name) + "=";
        for (int i = 1; i < argc; ++i) {
            const std::string arg(argv[i]);
            if (arg.rfind(prefix, 0) == 0) return arg.substr(prefix.size());
        }
        return std::nullopt;
    };
    const std::optional<std::string> mt5_a_arg =
        option_value("--mt5-profile-a");
    const std::optional<std::string> mt5_b_arg =
        option_value("--mt5-profile-b");
    std::optional<std::string> mt5_leg_arg = option_value("--mt5-profile");
    const std::optional<std::string> ctrade_arg =
        option_value("--ctrade-profile");
    const std::optional<std::string> strategy_override_arg =
        option_value("--strategy-override");
    const std::optional<std::string> risk_guard_arg =
        option_value("--risk-guard");
    const std::optional<std::string> symbol_arg = option_value("--symbol");
    const std::optional<std::string> wire_a_arg = option_value("--wire-a");
    const std::optional<std::string> wire_b_arg = option_value("--wire-b");
    const std::optional<std::string> mt4_a_arg =
        option_value("--mt4-profile-a");
    const std::optional<std::string> mt4_b_arg =
        option_value("--mt4-profile-b");
    const std::string cwd = []() -> std::string {
        std::error_code ec;
        const auto p = std::filesystem::current_path(ec);
        return ec ? std::string(".") : p.string();
    }();
    bool check_config = false;
    bool print_effective = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--check-config") == 0) check_config = true;
        if (std::strcmp(argv[i], "--print-effective") == 0)
            print_effective = true;
    }

    // Desktop launcher symbol selection. `--symbol` picks one canonical entry
    // out of the config `symbols` list (index alignment with hftfeed_symbol_key
    // and cfix_symbol is preserved when narrowing). `--wire-a/--wire-b` name the
    // same instrument on each broker terminal and must fit the char[12] wire
    // field. Validate the syntax here; membership is checked after config load.
    const auto validate_wire_arg = [](const char* flag,
                                      const std::optional<std::string>& value) {
        if (!value || hft::valid_wire_symbol(*value)) return true;
        std::printf("FATAL symbol: %s must be 1..11 chars of "
                    "[A-Za-z0-9._#-] (got '%s')\n",
                    flag, value->c_str());
        return false;
    };
    if (!validate_wire_arg("--wire-a", wire_a_arg) ||
        !validate_wire_arg("--wire-b", wire_b_arg)) {
        return 2;
    }
    if (symbol_arg && symbol_arg->empty()) {
        std::printf("FATAL symbol: --symbol requires a name\n");
        return 2;
    }

    std::string cfg_path = cfg_explicit ? *cfg_arg
                                        : find_config_dir() + "/mvp_config.json";
    std::string cfg_dir  = [&]() {
        const auto slash = cfg_path.find_last_of("/\\");
        return slash == std::string::npos ? std::string("config")
                                          : cfg_path.substr(0, slash);
    }();
    bool cfg_loaded  = false;
    AppConfig         cfg    = load_app_config(cfg_path, &cfg_loaded);
    RiskLimits  limits{};
    std::string risk_error;
    if (!limits.valid(&risk_error)) {
        std::printf("FATAL risk guard defaults: %s\n", risk_error.c_str());
        return 2;
    }
    bool cfix_sym_loaded = false; // --cfix-symbols applied

    // cFIX symbol-set override (UI editor): when --cfix-symbols=<path> is given
    // and the config is a cFIX quote mode, replace symbols/cfix_symbol (1:1
    // SecurityIDs) and the per-symbol economics from the override file. Runtime
    // only: the repo config is never modified. The overlay is prepended to
    // cfg.raw so <SYM>.point/contract_size/... resolve from it.
    if (const auto cfix_sym_arg = option_value("--cfix-symbols")) {
        const bool cfix_mode =
            cfg.mode == "cfix" || cfg.mode == "cfix-demo" ||
            cfg.order_venue == "cfixapi";
        if (!cfix_mode) {
            std::printf("FATAL config: --cfix-symbols requires a cfix mode "
                        "(got mode=%s order_venue=%s)\n",
                        cfg.mode.c_str(), cfg.order_venue.c_str());
            return 2;
        }
        std::ifstream sym_in(*cfix_sym_arg, std::ios::binary);
        if (!sym_in) {
            std::printf("FATAL config: --cfix-symbols cannot read %s\n",
                        cfix_sym_arg->c_str());
            return 2;
        }
        std::string sym_text((std::istreambuf_iterator<char>(sym_in)),
                             std::istreambuf_iterator<char>());
        std::vector<hft::CfixSymbolRow> sym_rows;
        std::string sym_error;
        if (!hft::parse_cfix_symbols(sym_text, sym_rows, &sym_error)) {
            std::printf("FATAL config: --cfix-symbols: %s\n",
                        sym_error.c_str());
            return 2;
        }
        std::string names;
        std::string ids;
        std::string overlay = "{\n";
        bool first = true;
        for (const auto& r : sym_rows) {
            if (!names.empty()) names += ',';
            names += r.name;
            if (!ids.empty()) ids += ',';
            ids += r.security_id;
            if (!first) overlay += ",\n";
            first = false;
            char buf[320];
            std::snprintf(
                buf, sizeof(buf),
                "  \"%s.point\": %.10g,\n  \"%s.contract_size\": %.10g%s",
                r.name.c_str(), r.point, r.name.c_str(), r.contract_size,
                r.max_spread_points > 0.0 ? "" : "");
            overlay += buf;
            if (r.max_spread_points > 0.0) {
                std::snprintf(buf, sizeof(buf),
                              ",\n  \"%s.max_spread_points\": %.10g",
                              r.name.c_str(), r.max_spread_points);
                overlay += buf;
            }
        }
        overlay += "\n}\n";
        cfg.symbols = names;
        cfg.cfix_symbol = ids;
        cfg.raw = overlay + cfg.raw;
        cfix_sym_loaded = true;
        if (!check_config)
            std::printf("cfix symbols override: %zu symbol(s) from %s\n",
                        sym_rows.size(), cfix_sym_arg->c_str());
    }

    std::size_t risk_guard_count = 0;
    std::string risk_guard_path;
    if (risk_guard_arg) {
        if (risk_guard_arg->empty()) {
            std::printf("FATAL risk guard: --risk-guard requires a path\n");
            return 2;
        }
        std::error_code ec;
        const auto abs_path =
            std::filesystem::absolute(*risk_guard_arg, ec);
        risk_guard_path = ec ? *risk_guard_arg : abs_path.string();
    } else {
        std::error_code ec;
        const auto sibling = std::filesystem::path(cfg_path).parent_path() /
                             "risk_guard.ini";
        if (std::filesystem::exists(sibling, ec))
            risk_guard_path = sibling.string();
    }
    if (!risk_guard_path.empty()) {
        std::string error;
        if (!apply_risk_guard_file(risk_guard_path, split_list(cfg.symbols),
                                   limits, &risk_guard_count, &error)) {
            std::printf("FATAL risk guard: %s: %s\n",
                        risk_guard_path.c_str(), error.c_str());
            return 2;
        }
        if (!check_config)
            std::printf("RISK GUARD: %zu key(s) from %s\n",
                        risk_guard_count, risk_guard_path.c_str());
    }

    // S20: an enabled but malformed schedule must never run with an
    // accidental "always open" behaviour.
    if (cfg.schedule.enabled && !cfg.schedule.valid) {
        std::printf("FATAL config: invalid schedule_* settings in %s\n",
                    cfg_path.c_str());
        std::printf("       schedule_start_utc/end_utc: HH:MM (00:00-23:59)\n");
        std::printf("       schedule_days: Mon..Sun, 1-7, *, ranges, CSV\n");
        std::printf("       schedule_news_blackouts: START/END;... ISO UTC Z\n");
        std::printf("       schedule_timezone: UTC|America/New_York|Europe/London\n");
        std::printf("       schedule_holidays: YYYY-MM-DD / MM-DD CSV\n");
        return 2;
    }
    if (!cfg.schedule_profiles_valid) {
        std::printf("FATAL config: invalid schedule_profiles section in %s\n",
                    cfg_path.c_str());
        std::printf("       schedule_profiles: up to 7 named ids "
                    "(letters/digits/_- , 1..15 chars)\n");
        std::printf("       per id: schedule.<id>.enabled/start_utc/"
                    "end_utc/days/timezone/holidays/news_blackouts/"
                    "close_all\n");
        return 2;
    }
    if (cfg.emergency_reconciler_sec < 0.0 ||
        cfg.emergency_resume_sec < 0.0) {
        std::printf("FATAL config: emergency_reconciler_sec and "
                    "emergency_resume_sec must be >= 0\n");
        return 2;
    }
    if (cfg.emergency_reconciler_sec > 0.0 &&
        cfg.emergency_reconciler_sec < 1.0) {
        std::printf("FATAL config: emergency_reconciler_sec must be "
                    "0 (off) or >= 1\n");
        return 2;
    }
    if (cfg.smart_close_slippage_pct < 1.0 ||
        cfg.smart_close_slippage_pct > 100.0) {
        std::printf("FATAL config: smart_close_slippage_pct must be "
                    "1..100\n");
        return 2;
    }
    if (cfg.broker_tp_pad_points < 0.0 ||
        cfg.broker_sl_pad_points < 0.0 ||
        cfg.breakeven_points < 0.0 || cfg.trailing_points < 0.0 ||
        cfg.trailing_step_points < 0.0 ||
        cfg.protect_throttle_ms < 50 || cfg.protect_throttle_ms > 5000) {
        std::printf("FATAL config: broker pads/breakeven/trailing must be "
                    ">= 0 and protect_throttle_ms 50..5000\n");
        return 2;
    }
    // S16: reference-provider set for single-leg momentum (OneLegMulti).
    const auto extra_feed_list = split_list(cfg.extra_feed_ports);
    std::vector<std::uint32_t> multi_fast_ids{cfg.fast_venue_id};
    std::vector<std::uint32_t> signal_ids;
    if (cfg.mode == "twoleg" && (!cfg.fast_venues.empty() ||
                                 !cfg.signal_venues.empty())) {
        std::printf("FATAL config: fast_venues/signal_venues are single-leg "
                    "only\n");
        return 2;
    }
    const auto add_reference_venue =
        [&](const std::string& csv, const char* key,
            std::vector<std::uint32_t>* role_ids) -> bool {
        for (const auto& item : split_list(csv)) {
            char* end = nullptr;
            const auto id = std::strtoul(item.c_str(), &end, 10);
            if (end == nullptr || *end != '\0' || id == 0) {
                std::printf("FATAL config: %s venue '%s' is not a number\n",
                            key, item.c_str());
                return false;
            }
            if (id == cfg.slow_venue_id ||
                (cfg.mode == "twoleg" && id == cfg.legb_venue_id)) {
                std::printf("FATAL config: %s venue %lu is an execution "
                            "leg\n", key, id);
                return false;
            }
            const bool known =
                id == cfg.fast_venue_id ||
                (id >= 4UL && id < 4UL + extra_feed_list.size());
            if (!known) {
                if (extra_feed_list.empty()) {
                    std::printf("FATAL config: %s venue %lu has no feed source "
                                "(primary fast=%u, extra_feed_ports empty)\n",
                                key, id,
                                static_cast<unsigned>(cfg.fast_venue_id));
                } else {
                    std::printf("FATAL config: %s venue %lu has no feed source "
                                "(primary fast=%u, extra feeds=4..%zu)\n",
                                key, id,
                                static_cast<unsigned>(cfg.fast_venue_id),
                                3u + extra_feed_list.size());
                }
                return false;
            }
            if (role_ids != nullptr &&
                std::find(role_ids->begin(), role_ids->end(),
                          static_cast<std::uint32_t>(id)) == role_ids->end())
                role_ids->push_back(static_cast<std::uint32_t>(id));
        }
        return true;
    };
    if (!add_reference_venue(cfg.fast_venues, "fast_venues",
                             &multi_fast_ids) ||
        !add_reference_venue(cfg.signal_venues, "signal_venues",
                            &signal_ids))
        return 2;
    if (cfg.volume_risk_pct < 0.0 || cfg.volume_risk_pct > 100.0) {
        std::printf("FATAL config: volume_risk_pct must be 0..100\n");
        return 2;
    }
    if (cfg.volume_equity_divider < 0.0) {
        std::printf("FATAL config: volume_equity_divider must be >= 0\n");
        return 2;
    }
    if (cfg.volume_risk_pct > 0.0 && cfg.volume_equity_divider > 0.0) {
        std::printf("FATAL config: set volume_risk_pct or "
                    "volume_equity_divider, not both\n");
        return 2;
    }
    if ((cfg.volume_risk_pct > 0.0 || cfg.volume_equity_divider > 0.0) &&
        cfg.account_equity <= 0.0) {
        std::printf("FATAL config: account_equity > 0 required for "
                    "risk%%/equity-divider sizing\n");
        return 2;
    }
    if (cfg.volume_min_lots < 0.01 ||
        cfg.volume_max_lots < cfg.volume_min_lots ||
        cfg.volume_step_lots < 0.01 ||
        cfg.volume_step_lots > cfg.volume_min_lots) {
        std::printf("FATAL config: volume_min_lots >= step >= 0.01 and "
                    "volume_max_lots >= volume_min_lots required\n");
        return 2;
    }
    if (cfg.ntrades < 1 || cfg.ntrades > 20) {
        std::printf("FATAL config: ntrades must be 1..20\n");
        return 2;
    }
    if (cfg.tp_sl_anchor != "entry" && cfg.tp_sl_anchor != "signal") {
        std::printf("FATAL config: tp_sl_anchor must be entry or signal\n");
        return 2;
    }
    // A3: a signal anchor is only restorable when the position journal is
    // active, which requires the EA order route. Without it a restart would
    // silently fall back to the entry fill; refuse instead of mis-behaving.
    if (cfg.tp_sl_anchor == "signal" && cfg.order_venue != "ea") {
        std::printf("FATAL config: tp_sl_anchor=signal requires order_venue=ea "
                    "(position journal)\n");
        return 2;
    }
    if (!std::isfinite(cfg.close_gap_points) || cfg.close_gap_points < 0.0 ||
        cfg.close_gap_points > 1e6 ||
        cfg.close_gap_start_delay_ms < 0 ||
        cfg.close_gap_start_delay_ms > 600000) {
        std::printf("FATAL config: close_gap_points 0..1e6 and "
                    "close_gap_start_delay_ms 0..600000\n");
        return 2;
    }
    // A4: a per-slot close-gap is unsafe without per-slot ticket mapping, so
    // refuse the combination rather than close the wrong legs.
    if (cfg.use_close_gap && cfg.mode == "twoleg") {
        const int slots = static_cast<int>(std::llround(
            lookup_num(cfg.raw, "pair_slots", 1.0)));
        if (slots > 1) {
            std::printf("FATAL config: use_close_gap with pair_slots>1 is not "
                        "supported (no per-slot ticket map); set pair_slots=1\n");
            return 2;
        }
    }
    if (cfg.trace_enabled &&
        (cfg.trace_dir.empty() || cfg.trace_feed_window_ms < 1.0 ||
         cfg.trace_feed_window_ms > 60000.0)) {
        std::printf("FATAL config: trace_enabled needs trace_dir and "
                    "trace_feed_window_ms 1..60000\n");
        return 2;
    }

    if (cfg_explicit && !cfg_loaded) {
        std::error_code ec;
        const auto abs_path = std::filesystem::absolute(cfg_path, ec);
        std::printf("FATAL config: explicit path missing or empty: %s\n",
                    ec ? cfg_path.c_str() : abs_path.string().c_str());
        std::printf("       cwd : %s\n", cwd.c_str());
        std::printf("       note: relative paths resolve from the current "
                    "directory, not the exe location\n");
        const std::string fname =
            std::filesystem::path(cfg_path).filename().string();
        for (const char* rel : {"../../config/", "../config/", "config/"}) {
            const std::string cand = std::string(rel) + fname;
            std::error_code ce;
            if (std::filesystem::exists(cand, ce))
                std::printf("       did you mean: %s\n", cand.c_str());
        }
        return 2;
    }

    // Connections window overrides (desktop UI -> engine). Passwords arrive
    // DPAPI-decrypted from %LOCALAPPDATA%\hft-platform\connections.json —
    // never from the repo config directory.
    bool legacy_conns_used = false; // legacy connections.json supplied a host
    {
        const Connections conns = load_connections();
        const bool store = connections_store_exists();
        // P2.2 precedence: a named profile (--ctrade-profile / --mt5|mt4-profile)
        // WINS over the legacy single-profile store. The legacy connections.json
        // must never bleed a stale host/username/port into a run that explicitly
        // selects a profile. It still fills domains with no profile (hftfeed, or
        // everything when no profile is chosen) for backward compatibility.
        const bool cfix_from_profile = ctrade_arg.has_value();
        const bool ports_from_profile =
            mt5_a_arg.has_value() || mt4_a_arg.has_value();
        if (store && !cfix_from_profile &&
            conns.cfix.host.empty() == false) {
            cfg.cfix_host           = conns.cfix.host;
            legacy_conns_used       = true;
            cfg.cfix_quote_port     = static_cast<std::uint16_t>(
                conns.cfix.use_ssl ? conns.cfix.port_ssl : conns.cfix.port_plain);
            // The UI's TLS switch is authoritative for BOTH FIX sessions:
            // selecting port_ssl while leaving the transport plain would send
            // the Logon password cleartext to a TLS port.
            cfg.cfix_quote_ssl      = conns.cfix.use_ssl;
            cfg.cfix_trade_ssl      = conns.cfix.use_ssl;
            if (conns.cfix.sender_comp_id.empty() == false)
                cfg.cfix_sender_comp_id = conns.cfix.sender_comp_id;
            cfg.cfix_target_comp_id = conns.cfix.target_comp_id;
        }
        if (!cfix_from_profile)
            cfg.cfix_password = conns.cfix.password; // may be empty
        // Only let the legacy store fill ports the config did NOT set
        // explicitly. Otherwise a stale connections.json bled a different
        // ea_port/feeder_port into a run whose config (e.g. chaos_replay) pins
        // them, breaking the HA/chaos drill. uses key presence, not value.
        const bool raw_has_ea_port =
            hft::lookup_str(cfg.raw, "ea_port", "\x01") != "\x01";
        const bool raw_has_slow_tcp =
            hft::lookup_str(cfg.raw, "slow_tcp_port", "\x01") != "\x01";
        if (store && !ports_from_profile && !raw_has_slow_tcp &&
            conns.mt5.feeder_port != 0)
            cfg.slow_tcp_port = conns.mt5.feeder_port;
        if (store && !ports_from_profile && !raw_has_ea_port &&
            conns.mt5.executor_port != 0)
            cfg.ea_port = conns.mt5.executor_port;
        if (store && conns.hftfeed.host.empty() == false) {
            cfg.hftfeed_host = conns.hftfeed.host;
            cfg.hftfeed_port = static_cast<std::uint16_t>(conns.hftfeed.port);
            if (conns.hftfeed.sender_comp_id.empty() == false)
                cfg.hftfeed_sender_comp_id = conns.hftfeed.sender_comp_id;
        }
        cfg.hftfeed_password = conns.hftfeed.password;
    }

    // cFIX password resolution: DPAPI store first, env fallback. Fail loudly
    // at startup — an empty password makes cServer drop the session instantly →
    // CLOSE_WAIT with no quotes and easy-to-miss silence.
    //
    // Named profiles (Connections -> Start) take precedence over the legacy
    // single-profile store. Passwords are decrypted by ProfileStore, so argv
    // never contains a secret.
    ProfileStore profile_store;
    Mt5Profile   mt5_a_profile{};
    Mt5Profile   mt5_b_profile{};
    Mt4Profile   mt4_a_profile{};
    Mt4Profile   mt4_b_profile{};
    CTradeProfile ctrade_profile{};
    bool         mt5_a_loaded = false;
    bool         mt5_b_loaded = false;
    bool         mt4_a_loaded = false;
    bool         mt4_b_loaded = false;
    bool         ctrade_loaded = false;

    if (mt4_a_arg && (mt5_a_arg || mt5_leg_arg)) {
        std::printf("FATAL profile: use either --mt5-profile-a/--mt5-profile "
                    "or --mt4-profile-a for leg A, not both\n");
        return 2;
    }
    if (mt4_b_arg && mt5_b_arg) {
        std::printf("FATAL profile: use either --mt5-profile-b or "
                    "--mt4-profile-b for leg B, not both\n");
        return 2;
    }

    if (mt5_a_arg && mt5_leg_arg) {
        std::printf("FATAL profile: use either --mt5-profile or "
                    "--mt5-profile-a, not both\n");
        return 2;
    }
    const std::optional<std::string> mt5_a_selected =
        mt5_a_arg ? mt5_a_arg : mt5_leg_arg;

    if (mt5_a_selected) {
        if (mt5_a_selected->empty()) {
            std::printf("FATAL profile: --mt5-profile requires a name\n");
            return 2;
        }
        std::string error;
        if (!profile_store.load_mt5(*mt5_a_selected, mt5_a_profile, &error)) {
            std::printf("FATAL profile A: %s\n", error.c_str());
            return 2;
        }
        cfg.slow_tcp_port = mt5_a_profile.feeder_port;
        cfg.ea_port       = mt5_a_profile.executor_port;
        mt5_a_loaded      = true;
    }
    if (mt5_b_arg) {
        if (mt5_b_arg->empty()) {
            std::printf("FATAL profile: --mt5-profile-b requires a name\n");
            return 2;
        }
        std::string error;
        if (!profile_store.load_mt5(*mt5_b_arg, mt5_b_profile, &error)) {
            std::printf("FATAL profile B: %s\n", error.c_str());
            return 2;
        }
        cfg.legb_tcp_port = mt5_b_profile.feeder_port;
        cfg.ea_port_b    = mt5_b_profile.executor_port;
        mt5_b_loaded     = true;
    }
    if (ctrade_arg) {
        if (ctrade_arg->empty()) {
            std::printf("FATAL profile: --ctrade-profile requires a name\n");
            return 2;
        }
        std::string error;
        if (!profile_store.load_ctrade(*ctrade_arg, ctrade_profile, &error)) {
            std::printf("FATAL profile cTrade: %s\n", error.c_str());
            return 2;
        }
        cfg.cfix_host          = ctrade_profile.host;
        cfg.cfix_quote_port    = ctrade_profile.port;
        cfg.cfix_quote_ssl     = ctrade_profile.use_ssl;
        cfg.cfix_trade_ssl     = ctrade_profile.use_ssl;
        cfg.cfix_sender_comp_id = ctrade_profile.sender_comp_id;
        cfg.cfix_target_comp_id = ctrade_profile.target_comp_id;
        cfg.cfix_sender_sub_id  = ctrade_profile.sender_sub_id;
        cfg.cfix_password       = ctrade_profile.password;
        // Tag 553 must match the profile's account; the config value is the
        // demo default and would otherwise be sent against a live SenderCompID.
        if (!ctrade_profile.username.empty())
            cfg.cfix_username = ctrade_profile.username;
        ctrade_loaded           = true;
    }
    if (mt4_a_arg) {
        if (mt4_a_arg->empty()) {
            std::printf("FATAL profile: --mt4-profile-a requires a name\n");
            return 2;
        }
        std::string error;
        if (!profile_store.load_mt4(*mt4_a_arg, mt4_a_profile, &error)) {
            std::printf("FATAL profile MT4 A: %s\n", error.c_str());
            return 2;
        }
        cfg.slow_tcp_port = mt4_a_profile.feeder_port;
        cfg.ea_port       = mt4_a_profile.executor_port;
        mt4_a_loaded      = true;
    }
    if (mt4_b_arg) {
        if (mt4_b_arg->empty()) {
            std::printf("FATAL profile: --mt4-profile-b requires a name\n");
            return 2;
        }
        std::string error;
        if (!profile_store.load_mt4(*mt4_b_arg, mt4_b_profile, &error)) {
            std::printf("FATAL profile MT4 B: %s\n", error.c_str());
            return 2;
        }
        cfg.legb_tcp_port = mt4_b_profile.feeder_port;
        cfg.ea_port_b    = mt4_b_profile.executor_port;
        mt4_b_loaded     = true;
    }

    // TwoLeg identity is the broker account, not the profile label. Refuse a
    // CLI launch that names two profiles for the same login/server, including
    // an MT5/MT4 cross-kind pair, before any socket or journal opens.
    if (cfg.mode == "twoleg") {
        const std::string* a_login = nullptr;
        const std::string* a_server = nullptr;
        const std::string* b_login = nullptr;
        const std::string* b_server = nullptr;
        if (mt5_a_loaded) {
            a_login = &mt5_a_profile.login;
            a_server = &mt5_a_profile.server;
        } else if (mt4_a_loaded) {
            a_login = &mt4_a_profile.login;
            a_server = &mt4_a_profile.server;
        }
        if (mt5_b_loaded) {
            b_login = &mt5_b_profile.login;
            b_server = &mt5_b_profile.server;
        } else if (mt4_b_loaded) {
            b_login = &mt4_b_profile.login;
            b_server = &mt4_b_profile.server;
        }
        if (a_login != nullptr && b_login != nullptr &&
            hft::same_broker_account(*a_login, *a_server, *b_login,
                                     *b_server)) {
            std::printf("FATAL profile: legs A and B use the same broker "
                        "account (login/server match); TwoLeg needs two "
                        "accounts\n");
            return 2;
        }
    }
    std::size_t strategy_override_count = 0;
    std::string strategy_override_path;
    std::vector<std::pair<std::string, std::string>> strategy_override_values;
    if (strategy_override_arg) {
        if (strategy_override_arg->empty()) {
            std::printf("FATAL strategy override: --strategy-override "
                        "requires a path\n");
            return 2;
        }
        std::error_code ec;
        const auto abs_path =
            std::filesystem::absolute(*strategy_override_arg, ec);
        strategy_override_path =
            ec ? *strategy_override_arg : abs_path.string();
        std::string error;
        if (!apply_strategy_override_file(
                strategy_override_path, cfg, limits,
                &strategy_override_count, &strategy_override_values, &error)) {
            std::printf("FATAL strategy override: %s: %s\n",
                        strategy_override_path.c_str(), error.c_str());
            return 2;
        }
        if (!check_config)
            std::printf("STRATEGY override: %zu key(s) from %s\n",
                        strategy_override_count,
                        strategy_override_path.c_str());
    }

    if (!check_config) {
        if (mt5_a_loaded)
            std::printf("PROFILE mt5 A '%s': feeder=%u executor=%u\n",
                        mt5_a_profile.name.c_str(),
                        static_cast<unsigned>(mt5_a_profile.feeder_port),
                        static_cast<unsigned>(mt5_a_profile.executor_port));
        if (mt5_b_loaded)
            std::printf("PROFILE mt5 B '%s': feeder=%u executor=%u\n",
                        mt5_b_profile.name.c_str(),
                        static_cast<unsigned>(mt5_b_profile.feeder_port),
                        static_cast<unsigned>(mt5_b_profile.executor_port));
        if (mt4_a_loaded)
            std::printf("PROFILE mt4 A '%s': feeder=%u executor=%u\n",
                        mt4_a_profile.name.c_str(),
                        static_cast<unsigned>(mt4_a_profile.feeder_port),
                        static_cast<unsigned>(mt4_a_profile.executor_port));
        if (mt4_b_loaded)
            std::printf("PROFILE mt4 B '%s': feeder=%u executor=%u\n",
                        mt4_b_profile.name.c_str(),
                        static_cast<unsigned>(mt4_b_profile.feeder_port),
                        static_cast<unsigned>(mt4_b_profile.executor_port));
        if (ctrade_loaded)
            std::printf("PROFILE cTrade '%s': host=%s port=%u sender=%s "
                        "target=%s sub=%s password=%s\n",
                        ctrade_profile.name.c_str(),
                        ctrade_profile.host.c_str(),
                        static_cast<unsigned>(ctrade_profile.port),
                        ctrade_profile.sender_comp_id.c_str(),
                        ctrade_profile.target_comp_id.c_str(),
                        ctrade_profile.sender_sub_id.c_str(),
                        ctrade_profile.password.empty() ? "missing"
                                                          : "present");
    }

    if (cfg.cfix_password.empty()) {
        if (const char* pw = std::getenv("CFIXAPI_PASSWORD")) cfg.cfix_password = pw;
    }
    if (cfg.cfix_password.empty() &&
        (cfg.mode == "cfix" || cfg.mode == "cfix-demo" || cfg.order_venue == "cfixapi")) {
        std::printf("WARNING cfix: password empty — set CFIXAPI_PASSWORD or save it "
                    "in the Connections window; cServer will reject the logon\n");
    }

    // S24: TLS FIX validation before any session is constructed. The vendored
    // mbedTLS 3 backend is built for TLS 1.2 only; refusing a legacy protocol
    // here is safer than letting a venue-bound session retry forever.
    {
        const auto check_tls =
            [](const char* name, bool ssl, std::string& version) {
                if (!ssl) return true;
                if (version.empty()) version = "TLS12";
                if (version == "TLS12") return true;
                std::printf("FATAL %s tls: '%s' unsupported — vendored mbedTLS 3 "
                            "backend is TLS 1.2 only (set %s_tls=TLS12)\n",
                            name, version.c_str(), name);
                return false;
            };
        bool tls_ok = true;
        if (cfg.mode == "hftfeed")
            tls_ok &= check_tls("hftfeed", cfg.hftfeed_ssl, cfg.hftfeed_tls);
        if (cfg.mode == "cfix" || cfg.mode == "cfix-demo")
            tls_ok &= check_tls("cfix_quote", cfg.cfix_quote_ssl,
                                cfg.cfix_quote_tls);
        if (cfg.order_venue == "cfixapi")
            tls_ok &= check_tls("cfix_trade", cfg.cfix_trade_ssl,
                                cfg.cfix_trade_tls);
        if (cfg.order_venue == "fix")
            tls_ok &= check_tls("orderfix", cfg.orderfix_ssl,
                                cfg.orderfix_tls);
        if (cfg.fix_log_enabled && cfg.fix_log_dir.empty()) {
            std::printf("FATAL fix logs: fix_log_enabled=1 but fix_log_dir "
                        "is empty\n");
            tls_ok = false;
        }
        if (!tls_ok) return 2;
    }

    auto symbol_names = split_list(cfg.symbols);
    auto hftfeed_keys = split_list(cfg.hftfeed_symbol_key);
    auto cfix_ids     = split_list(cfg.cfix_symbol);
    if (symbol_names.empty()) {
        std::printf("error: config 'symbols' list is empty\n");
        return 1;
    }
    // Every canonical symbol is stored in TickData/OrderRequest char[12]
    // buffers, so it must fit 1..11 printable chars. Reject too-long or
    // non-printable names up front instead of silently truncating (which would
    // mis-route orders once many broker symbols are in play).
    for (const auto& nm : symbol_names) {
        if (!hft::valid_wire_symbol(nm)) {
            std::printf("FATAL config: symbol '%s' is invalid: canonical "
                        "symbols must be 1..11 chars of [A-Za-z0-9._#-] "
                        "(map long broker names via <SYM>.wire_symbol)\n",
                        nm.c_str());
            return 2;
        }
    }
    // Index-mapping contract: cfix_symbol[i] is the SecurityID for symbols[i].
    // A count mismatch silently mis-maps ids (or falls back to the last id),
    // so reject it whenever the cFIX quote session is in use. Discovery walks
    // the whole Security List and needs no per-symbol id.
    if ((cfg.mode == "cfix" || cfg.mode == "cfix-demo" ||
         cfg.order_venue == "cfixapi") &&
        !cfg.cfix_discover && !cfix_ids.empty() &&
        cfix_ids.size() != symbol_names.size()) {
        std::printf("FATAL config: cfix_symbol has %zu ids but symbols has %zu; "
                    "they must be index-aligned (1:1)\n",
                    cfix_ids.size(), symbol_names.size());
        return 2;
    }
    // Strategy Trading symbol picker: narrow every index-aligned list to the
    // one selected instrument. Failing here is safer than silently trading the
    // first configured symbol with the wrong venue id.
    if (symbol_arg) {
        std::size_t symbol_index = 0;
        std::string select_error;
        if (!hft::select_config_symbol(symbol_names, *symbol_arg, &symbol_index,
                                       &select_error)) {
            std::printf("FATAL symbol: %s\n", select_error.c_str());
            return 2;
        }
        if ((cfg.mode == "cfix" || cfg.mode == "cfix-demo") &&
            !cfg.cfix_discover && symbol_index >= cfix_ids.size()) {
            std::printf("FATAL symbol: '%s' has no cfix_symbol id (index %zu "
                        ">= %zu)\n",
                        symbol_names[symbol_index].c_str(), symbol_index,
                        cfix_ids.size());
            return 2;
        }
        const std::string selected = symbol_names[symbol_index];
        if (!hftfeed_keys.empty()) {
            const std::string key = symbol_index < hftfeed_keys.size()
                                        ? hftfeed_keys[symbol_index]
                                        : hftfeed_keys.back();
            hftfeed_keys.assign(1, key);
        }
        if (!cfix_ids.empty()) {
            const std::string id = symbol_index < cfix_ids.size()
                                       ? cfix_ids[symbol_index]
                                       : cfix_ids.back();
            cfix_ids.assign(1, id);
        }
        symbol_names.assign(1, selected);
        std::printf("SYMBOL select: %s (config index %zu)\n",
                    selected.c_str(), symbol_index);
    }

    // Per-venue wire symbol: the name the broker terminal/chart actually quotes.
    // CLI wins, then the venue's provider.<id>.symbol_map (FROM=TO), then the
    // global symbol_map. Empty means the venue already speaks canonically.
    const std::string canonical_symbol = symbol_names.front();
    const auto resolve_wire =
        [&](const std::optional<std::string>& cli,
            std::uint32_t venue_id) -> std::string {
        if (cli) return *cli;
        const std::string key =
            "provider." + std::to_string(venue_id) + ".symbol_map";
        std::string map = lookup_str(cfg.raw, key, "");
        if (map.empty()) map = lookup_str(cfg.raw, "symbol_map", "");
        for (const auto& kv : split_list(map)) {
            const auto eq = kv.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 >= kv.size())
                continue;
            if (kv.substr(eq + 1) == canonical_symbol)
                return kv.substr(0, eq);
        }
        return {};
    };
    const std::string wire_a =
        resolve_wire(wire_a_arg, cfg.slow_venue_id);
    const std::string wire_b =
        resolve_wire(wire_b_arg, cfg.legb_venue_id);
    if (!wire_a.empty() && !hft::valid_wire_symbol(wire_a)) {
        std::printf("FATAL symbol: wire A '%s' is not a valid terminal "
                    "symbol\n", wire_a.c_str());
        return 2;
    }
    if (!wire_b.empty() && !hft::valid_wire_symbol(wire_b)) {
        std::printf("FATAL symbol: wire B '%s' is not a valid terminal "
                    "symbol\n", wire_b.c_str());
        return 2;
    }
    if (!wire_a.empty())
        std::printf("SYMBOL wire A: %s -> %s\n", wire_a.c_str(),
                    canonical_symbol.c_str());
    if (!wire_b.empty())
        std::printf("SYMBOL wire B: %s -> %s\n", wire_b.c_str(),
                    canonical_symbol.c_str());

    // P2.1: explicit effective-config report. After every override layer has
    // been applied, print the final value of the connection/critical fields and
    // WHICH layer supplied it (config / cfix-symbols / legacy / profile / cli /
    // override). This makes precedence visible so "a leftover value won" is
    // never a silent surprise. `--print-effective` prints it then exits 0.
    if (print_effective) {
        const char* src_conn =
            ctrade_loaded ? "profile(--ctrade-profile)"
            : (legacy_conns_used ? "legacy(connections.json)" : "config");
        const char* src_ports =
            (mt5_a_loaded || mt4_a_loaded) ? "profile(--mt5/mt4-profile)"
            : (legacy_conns_used ? "legacy(connections.json)" : "config");
        const char* src_syms = cfix_sym_loaded ? "--cfix-symbols" : "config";
        const char* src_wire_a = wire_a_arg ? "--wire-a"
                                 : (wire_a.empty() ? "-" : "symbol_map");
        std::printf("EFFECTIVE CONFIG (source in parentheses)\n");
        std::printf("  mode          : %s\n", cfg.mode.c_str());
        std::printf("  cfix host     : %s  (%s)\n", cfg.cfix_host.c_str(),
                    src_conn);
        std::printf("  cfix port     : %u  ssl=%d  (%s)\n",
                    static_cast<unsigned>(cfg.cfix_quote_port),
                    cfg.cfix_quote_ssl ? 1 : 0, src_conn);
        std::printf("  cfix sender   : %s  (%s)\n",
                    cfg.cfix_sender_comp_id.c_str(), src_conn);
        std::printf("  cfix target   : %s  (%s)\n",
                    cfg.cfix_target_comp_id.c_str(), src_conn);
        std::printf("  cfix sub      : %s  (%s)\n",
                    cfg.cfix_sender_sub_id.c_str(), src_conn);
        std::printf("  cfix username : %s  (%s)\n",
                    cfg.cfix_username.c_str(),
                    ctrade_loaded ? "profile(--ctrade-profile)" : "config");
        std::printf("  slow port     : %u  ea port %u  (%s)\n",
                    static_cast<unsigned>(cfg.slow_tcp_port),
                    static_cast<unsigned>(cfg.ea_port), src_ports);
        std::printf("  symbols       : %s  (%s)\n", cfg.symbols.c_str(),
                    src_syms);
        std::printf("  cfix_symbol   : %s  (%s)\n", cfg.cfix_symbol.c_str(),
                    src_syms);
        std::printf("  wire A        : %s  (%s)\n",
                    wire_a.empty() ? "-" : wire_a.c_str(), src_wire_a);
        const char* src_wire_b = wire_b_arg ? "--wire-b"
                                 : (wire_b.empty() ? "-" : "symbol_map");
        std::printf("  wire B        : %s  (%s)\n",
                    wire_b.empty() ? "-" : wire_b.c_str(), src_wire_b);
        std::printf("  strategy ovr  : %s\n",
                    strategy_override_arg ? "applied" : "-");
        std::printf("  presets       : %s\n",
                    cfg.preset_autoload ? "autoload on" : "off");
        std::printf("  password      : %s\n",
                    cfg.cfix_password.empty() ? "missing" : "present");
    }
    if (print_effective && !check_config) return 0;

    // EA feeder for a leg: rename the terminal's wire symbol to the canonical
    // strategy symbol at ingest, so every downstream consumer (strategy, risk,
    // journal) keeps speaking config symbols.
    const auto maybe_wire =
        [&](std::unique_ptr<IMarketDataSource> source,
            const std::string& wire) -> std::unique_ptr<IMarketDataSource> {
        if (wire.empty() || wire == canonical_symbol) return source;
        std::vector<std::pair<std::string, std::string>> remap;
        remap.emplace_back(wire, canonical_symbol);
        return std::make_unique<SymbolRemapSource>(std::move(source),
                                                   std::move(remap));
    };
    const auto make_wire_source =
        [&](std::uint16_t port, std::uint32_t venue_id,
            const std::string& wire) -> std::unique_ptr<IMarketDataSource> {
        return maybe_wire(std::make_unique<TcpSource>(port, venue_id), wire);
    };

    if (cfg.max_instances < 1 || cfg.max_instances > 32) {
        std::printf("FATAL config: max_instances must be 1..32\n");
        return 2;
    }
    struct LoadedPreset {
        hft::InstancePreset preset;
        std::string         path;
    };
    std::vector<LoadedPreset> loaded_presets;
    std::map<std::string, std::size_t> loaded_preset_by_name;
    if (cfg.preset_autoload && !cfg.preset_dir.empty()) {
        std::error_code dir_ec;
        const std::filesystem::path dir(cfg.preset_dir);
        if (std::filesystem::is_directory(dir, dir_ec)) {
            std::vector<std::filesystem::path> files;
            for (std::filesystem::directory_iterator it(dir, dir_ec), end;
                 it != end && !dir_ec; it.increment(dir_ec)) {
                if (!it->is_regular_file(dir_ec)) continue;
                if (it->path().extension() == ".preset")
                    files.push_back(it->path());
            }
            std::sort(files.begin(), files.end());
            for (const auto& file : files) {
                hft::InstancePreset preset;
                std::string preset_error;
                if (!preset.load_file(file.string(), &preset_error)) {
                    std::printf("WARN  preset %s ignored: %s\n",
                                file.string().c_str(),
                                preset_error.c_str());
                    continue;
                }
                const std::string want_file =
                    hft::instance_preset_filename(preset.instance);
                if (file.filename().string() != want_file) {
                    std::printf("WARN  preset %s ignored: file name does "
                                "not match instance '%s'\n",
                                file.string().c_str(),
                                preset.instance.c_str());
                    continue;
                }
                if (std::find(symbol_names.begin(), symbol_names.end(),
                              preset.symbol) == symbol_names.end()) {
                    std::printf("WARN  preset %s ignored: symbol '%s' is not "
                                "configured\n",
                                file.string().c_str(),
                                preset.symbol.c_str());
                    continue;
                }
                if (loaded_preset_by_name.count(preset.instance) != 0) {
                    std::printf("WARN  preset %s ignored: duplicate instance "
                                "'%s'\n",
                                file.string().c_str(),
                                preset.instance.c_str());
                    continue;
                }
                loaded_preset_by_name.emplace(preset.instance,
                                              loaded_presets.size());
                loaded_presets.push_back(
                    LoadedPreset{std::move(preset), file.string()});
            }
            if (!loaded_presets.empty())
                std::printf("presets: %zu file(s) from %s\n",
                            loaded_presets.size(), cfg.preset_dir.c_str());
        }
    }

    // S4: cost-aware gap engine settings (process-wide gap_* plus optional
    // <SYMBOL>.gap_* overrides). Fail closed on malformed values.
    std::map<std::string, GapEngineConfig> gap_configs;
    {
        // Momentum-quality filters (MinGapFast/FastCoef) default OFF here so
        // existing configs and the chaos/acceptance tests are not silently
        // gated. Enable per symbol via <SYM>.gap_min_gap_fast_points /
        // gap_min_fast_coef when a momentum impulse filter is wanted.
        GapEngineConfig gap_base{};
        GapEngineConfig global_gap{};
        std::string gap_error;
        if (!load_gap_engine_config(cfg.raw, std::string(),
                                    gap_base, global_gap,
                                    &gap_error)) {
            std::printf("FATAL gap config: %s\n", gap_error.c_str());
            return 2;
        }
        for (const auto& sym : symbol_names) {
            GapEngineConfig symbol_gap{};
            if (!load_gap_engine_config(cfg.raw, sym + ".", global_gap,
                                        symbol_gap, &gap_error)) {
                std::printf("FATAL gap config %s: %s\n", sym.c_str(),
                            gap_error.c_str());
                return 2;
            }
            gap_configs[sym] = symbol_gap;
        }
    }

    // S11: process-wide exec_* defaults plus optional <SYMBOL>.exec_*
    // overrides. Unknown/unsupported values abort before any socket opens.
    std::map<std::string, hft::ExecutionPolicy> exec_policies;
    {
        hft::ExecutionPolicy base{};
        base.open_type = cfg.entry_order_type;
        base.open_offset_points = cfg.entry_limit_offset_points;
        hft::ExecutionPolicy global = base;
        std::string exec_error;
        if (!hft::load_execution_policy(cfg.raw, std::string(), base,
                                        global, &exec_error)) {
            std::printf("FATAL exec config: %s\n", exec_error.c_str());
            return 2;
        }
        for (const auto& sym : symbol_names) {
            // Per-symbol entry order type/offset ("<SYM>.entry_order_type",
            // "<SYM>.entry_limit_offset_points"), defaulting to the global
            // entry_* values already carried by `global`. The overlay makes
            // these overrideable too. The execution-policy loader can still
            // refine them via "<SYM>.exec_open_type"/".exec_open_offset_points".
            hft::ExecutionPolicy sym_base = global;
            sym_base.open_type = lookup_str(cfg.raw, sym + ".entry_order_type",
                                            global.open_type);
            sym_base.open_offset_points =
                lookup_num(cfg.raw, sym + ".entry_limit_offset_points",
                           global.open_offset_points);
            hft::ExecutionPolicy policy = sym_base;
            if (!hft::load_execution_policy(cfg.raw, sym + ".", sym_base,
                                            policy, &exec_error)) {
                std::printf("FATAL exec config %s: %s\n", sym.c_str(),
                            exec_error.c_str());
                return 2;
            }
            if (policy.open_type != "market" && policy.open_type != "limit" &&
                policy.open_type != "stop" && policy.open_type != "postonly") {
                std::printf("FATAL exec config %s: entry_order_type must be "
                            "market|limit|stop|postonly (got '%s')\n",
                            sym.c_str(), policy.open_type.c_str());
                return 2;
            }
            exec_policies[sym] = policy;
        }
    }

    // S14 MultiLegSpread: per-symbol N-broker spread. The list names the
    // execution venues that receive quotes and may take either leg; the
    // strategy picks the cheapest ask vs the richest bid each event.
    std::map<std::string, std::vector<MultiLegVenueSpec>> multi_specs;
    std::map<std::string, Nanos> multi_confirm_ns;
    std::map<std::string, std::shared_ptr<MultiLegPairBook>> multi_books;
    if (cfg.order_venue == "ea") {
        const auto ex_ea = split_list(cfg.extra_ea_ports);
        const auto ex_feed = split_list(cfg.extra_feed_ports);
        const auto route_ok = [&](std::uint32_t v) {
            if (v == cfg.slow_venue_id) return cfg.ea_port > 0;
            if (v == cfg.legb_venue_id)
                return cfg.mode == "twoleg" && cfg.ea_port_b > 0;
            if (v < 4) return false;
            const std::size_t i = v - 4;
            if (i >= ex_ea.size() || i >= ex_feed.size()) return false;
            return std::atoi(ex_ea[i].c_str()) > 0 &&
                   std::atoi(ex_feed[i].c_str()) > 0;
        };
        for (const auto& nm : symbol_names) {
            const std::string csv = lookup_str(
                cfg.raw, nm + ".multileg_venues",
                lookup_str(cfg.raw, "multileg_venues", ""));
            if (csv.empty()) continue;
            const auto ids = split_list(csv);
            if (ids.size() < 3) {
                std::printf("FATAL config: %s.multileg_venues needs >= 3 "
                            "brokers (got %zu); two legs use twoleg\n",
                            nm.c_str(), ids.size());
                return 2;
            }
            std::vector<MultiLegVenueSpec> specs;
            bool has_slow = false;
            for (const auto& item : ids) {
                char* end = nullptr;
                const auto id = std::strtoul(item.c_str(), &end, 10);
                if (end == nullptr || *end != '\0' || id == 0) {
                    std::printf("FATAL config: %s.multileg_venues venue "
                                "'%s' is not a number\n",
                                nm.c_str(), item.c_str());
                    return 2;
                }
                if (!route_ok(static_cast<std::uint32_t>(id))) {
                    std::printf("FATAL config: %s.multileg_venues venue %lu "
                                "has no EA route/feed (need ea_port, "
                                "ea_port_b for venue 3, or extra_ea_ports/"
                                "extra_feed_ports for 4+)\n",
                                nm.c_str(), id);
                    return 2;
                }
                for (const auto& s : specs) {
                    if (s.venue_id == static_cast<std::uint32_t>(id)) {
                        std::printf("FATAL config: %s.multileg_venues venue "
                                    "%lu repeated\n", nm.c_str(), id);
                        return 2;
                    }
                }
                if (static_cast<std::uint32_t>(id) ==
                    cfg.slow_venue_id)
                    has_slow = true;
                specs.push_back({static_cast<std::uint32_t>(id), 1.0});
            }
            if (!has_slow) {
                std::printf("FATAL config: %s.multileg_venues must include "
                            "slow_venue_id=%u (the execution account)\n",
                            nm.c_str(), static_cast<unsigned>(cfg.slow_venue_id));
                return 2;
            }
            const auto ml_engines = split_list(
                lookup_str(cfg.raw, nm + ".engines", cfg.strategy));
            if (ml_engines.size() != specs.size()) {
                std::printf("FATAL config: %s.engines needs %zu entries "
                            "(one twoleg engine per multileg venue)\n",
                            nm.c_str(), specs.size());
                return 2;
            }
            for (const auto& eng_name : ml_engines) {
                if (eng_name != "twoleg") {
                    std::printf("FATAL config: %s.multileg_venues requires "
                                "every engine to be twoleg\n", nm.c_str());
                    return 2;
                }
            }
            const auto engine_venues_for_symbol = split_list(
                lookup_str(cfg.raw, nm + ".engine_venues", ""));
            if (engine_venues_for_symbol.size() != specs.size()) {
                std::printf("FATAL config: %s.engine_venues needs %zu "
                            "venue ids matching multileg_venues\n",
                            nm.c_str(), specs.size());
                return 2;
            }
            for (const auto& s : specs) {
                const std::string want = std::to_string(s.venue_id);
                if (std::find(engine_venues_for_symbol.begin(),
                              engine_venues_for_symbol.end(),
                              want) == engine_venues_for_symbol.end()) {
                    std::printf("FATAL config: %s.engine_venues is missing "
                                "multileg venue %s\n", nm.c_str(),
                                want.c_str());
                    return 2;
                }
            }
            const std::string mult_csv = lookup_str(
                cfg.raw, nm + ".multileg_multipliers",
                lookup_str(cfg.raw, "multileg_multipliers", ""));
            const auto mult_items = split_list(mult_csv);
            if (!mult_items.empty() && mult_items.size() != 1 &&
                mult_items.size() != specs.size()) {
                std::printf("FATAL config: %s.multileg_multipliers needs 1 "
                            "or %zu values\n", nm.c_str(), specs.size());
                return 2;
            }
            for (std::size_t i = 0; i < mult_items.size(); ++i) {
                char* end = nullptr;
                const double mult = std::strtod(mult_items[i].c_str(), &end);
                if (end == nullptr || *end != '\0' || !std::isfinite(mult) ||
                    mult <= 0.0 || mult > 1.0e6) {
                    std::printf("FATAL config: %s.multileg_multipliers "
                                "'%s' must be > 0\n", nm.c_str(),
                                mult_items[i].c_str());
                    return 2;
                }
                if (mult_items.size() == 1) {
                    for (auto& s : specs) s.price_multiplier = mult;
                    break;
                }
                specs[i].price_multiplier = mult;
            }
            const double confirm_ms = lookup_num(
                cfg.raw, nm + ".multileg_confirm_ms",
                lookup_num(cfg.raw, "multileg_confirm_ms", 0.0));
            if (confirm_ms < 0.0 || confirm_ms > 600000.0 ||
                !std::isfinite(confirm_ms)) {
                std::printf("FATAL config: %s.multileg_confirm_ms must be "
                            "0..600000\n", nm.c_str());
                return 2;
            }
            multi_confirm_ns[nm] =
                static_cast<Nanos>(std::llround(confirm_ms * 1e6));
            multi_specs[nm] = std::move(specs);
            multi_books[nm] = std::make_shared<MultiLegPairBook>();
        }
    } else {
        for (const auto& nm : symbol_names) {
            const std::string csv = lookup_str(
                cfg.raw, nm + ".multileg_venues",
                lookup_str(cfg.raw, "multileg_venues", ""));
            if (!csv.empty()) {
                std::printf("FATAL config: %s.multileg_venues requires "
                            "order_venue=ea\n", nm.c_str());
                return 2;
            }
        }
    }

    // S15 OneLegHidden: 2 slow brokers + 1 fast trigger. The engine list has
    // exactly two "hidden" entries (primary, hedge) and engine_venues must name
    // both execution venues; the fast venue is reference-only.
    std::map<std::string, HiddenPlan> hidden_plans;
    {
        const auto ex_ea = split_list(cfg.extra_ea_ports);
        const auto ex_feed = split_list(cfg.extra_feed_ports);
        const auto route_ok = [&](std::uint32_t v) {
            if (v == cfg.slow_venue_id) return cfg.ea_port > 0;
            if (v == cfg.legb_venue_id)
                return cfg.mode == "twoleg" && cfg.ea_port_b > 0;
            if (v < 4) return false;
            const std::size_t i = v - 4;
            return i < ex_ea.size() && i < ex_feed.size() &&
                   std::atoi(ex_ea[i].c_str()) > 0 &&
                   std::atoi(ex_feed[i].c_str()) > 0;
        };
        const auto feed_ok = [&](std::uint32_t v) {
            if (v >= 4) {
                const std::size_t i = v - 4;
                return i < ex_feed.size() &&
                       std::atoi(ex_feed[i].c_str()) > 0;
            }
            // twoleg mode wires only broker A (:slow_tcp) and broker B
            // (:legb_tcp); a FAST reference must arrive on an extra feed.
            if (cfg.mode == "twoleg")
                return v == cfg.slow_venue_id || v == cfg.legb_venue_id;
            return v == cfg.fast_venue_id || v == cfg.slow_venue_id;
        };
        for (const auto& nm : symbol_names) {
            const auto eng_list = split_list(
                lookup_str(cfg.raw, nm + ".engines", cfg.strategy));
            std::size_t hidden_count = 0;
            for (const auto& e : eng_list)
                if (e == "hidden") ++hidden_count;
            if (hidden_count == 0) continue;
            if (cfg.order_venue != "ea") {
                std::printf("FATAL config: %s.hidden engines require "
                            "order_venue=ea\n", nm.c_str());
                return 2;
            }
            if (multi_specs.count(nm) != 0) {
                std::printf("FATAL config: %s cannot combine multileg_venues "
                            "and hidden engines\n", nm.c_str());
                return 2;
            }
            if (hidden_count != 2 || eng_list.size() != 2) {
                std::printf("FATAL config: %s.hidden needs exactly 2 engines "
                            "(primary + hedge slow broker)\n", nm.c_str());
                return 2;
            }
            const auto parse_venue =
                [&](const std::string& suffix,
                    std::uint32_t fallback) -> std::uint32_t {
                const std::string value = lookup_str(
                    cfg.raw, nm + "." + suffix,
                    lookup_str(cfg.raw, suffix,
                               std::to_string(fallback)));
                char* end = nullptr;
                const auto id = std::strtoul(value.c_str(), &end, 10);
                if (end == nullptr || *end != '\0' || id == 0) {
                    std::printf("FATAL config: %s.%s '%s' is not a venue "
                                "id\n", nm.c_str(), suffix.c_str(),
                                value.c_str());
                    return 0;
                }
                return static_cast<std::uint32_t>(id);
            };
            HiddenPlan hp{};
            hp.fast_venue = parse_venue("hidden_fast_venue",
                                        cfg.fast_venue_id);
            hp.primary_venue = parse_venue("hidden_primary_venue",
                                            cfg.slow_venue_id);
            hp.hedge_venue = parse_venue("hidden_hedge_venue",
                                         cfg.legb_venue_id);
            if (hp.fast_venue == 0 || hp.primary_venue == 0 ||
                hp.hedge_venue == 0)
                return 2;
            if (hp.fast_venue == hp.primary_venue ||
                hp.fast_venue == hp.hedge_venue ||
                hp.primary_venue == hp.hedge_venue) {
                std::printf("FATAL config: %s hidden venues must be "
                            "distinct (fast=%u primary=%u hedge=%u)\n",
                            nm.c_str(), static_cast<unsigned>(hp.fast_venue),
                            static_cast<unsigned>(hp.primary_venue),
                            static_cast<unsigned>(hp.hedge_venue));
                return 2;
            }
            if (!feed_ok(hp.fast_venue) || !route_ok(hp.primary_venue) ||
                !route_ok(hp.hedge_venue)) {
                std::printf("FATAL config: %s hidden venue has no feed/EA "
                            "route (fast=%u primary=%u hedge=%u)\n",
                            nm.c_str(), static_cast<unsigned>(hp.fast_venue),
                            static_cast<unsigned>(hp.primary_venue),
                            static_cast<unsigned>(hp.hedge_venue));
                return 2;
            }
            const auto hven = split_list(
                lookup_str(cfg.raw, nm + ".engine_venues", ""));
            if (hven.size() != 2 ||
                std::find(hven.begin(), hven.end(),
                          std::to_string(hp.primary_venue)) == hven.end() ||
                std::find(hven.begin(), hven.end(),
                          std::to_string(hp.hedge_venue)) == hven.end()) {
                std::printf("FATAL config: %s.engine_venues must be the two "
                            "hidden slow venues %u,%u\n", nm.c_str(),
                            static_cast<unsigned>(hp.primary_venue),
                            static_cast<unsigned>(hp.hedge_venue));
                return 2;
            }
            const double release_ms = lookup_num(
                cfg.raw, nm + ".hidden_release_ms",
                lookup_num(cfg.raw, "hidden_release_ms", 1000.0));
            if (release_ms < 0.0 || release_ms > 600000.0 ||
                !std::isfinite(release_ms)) {
                std::printf("FATAL config: %s.hidden_release_ms must be "
                            "0..600000\n", nm.c_str());
                return 2;
            }
            hp.release_ns = static_cast<Nanos>(
                std::llround(release_ms * 1e6));
            hp.state = std::make_shared<HiddenPairState>();
            hidden_plans[nm] = std::move(hp);
        }
    }

    // S13 PairSpec: confirmation persistence for classic TwoLeg plus the
    // basket money TP/SL shared by TwoLeg and S14. Parsed before
    // --check-config exits so a malformed risk floor cannot hide until the
    // first order.
    struct PairSettings {
        Nanos  confirm_ns     = 0;
        double tp_money       = 0.0;
        double sl_money       = 0.0;
        int    slots          = 1;   // S13 pair_slots
        Nanos  slot_wait_ns   = 0;   // S13 pair_slot_wait_ms
        double slot_dd_points = 0.0; // S13 pair_slot_dd_points (0 = off)
    };
    std::map<std::string, PairSettings> pair_settings;
    for (const auto& nm : symbol_names) {
        const std::string pf = nm + ".";

        // ml_alpha must name its model explicitly. A silent fallback to some
        // other symbol's model (historically models/eurusd_linear.json) would
        // run EURUSD weights on a symbol with a different point_px and score
        // garbage without any error. Require <SYM>.ml_model; the only tolerated
        // default is a per-symbol file models/<SYM>_linear.json, and it must
        // exist. Fail closed (exit 2) before --check-config exits and before any
        // engine runs.
        {
            const std::string engines_list =
                lookup_str(cfg.raw, nm + ".engines", cfg.strategy);
            bool wants_ml = false;
            for (const auto& st : split_list(engines_list))
                if (st == "ml_alpha") { wants_ml = true; break; }
            if (wants_ml) {
                const std::string model_key = pf + "ml_model";
                const std::string model_path =
                    resolve_ml_model_path(cfg.raw, nm);
                std::error_code mec;
                if (!std::filesystem::exists(model_path, mec)) {
                    std::printf(
                        "FATAL config: %s uses ml_alpha but has no %s and no "
                        "per-symbol default '%s' exists; set %s explicitly "
                        "(no cross-symbol model fallback)\n",
                        nm.c_str(), model_key.c_str(), model_path.c_str(),
                        model_key.c_str());
                    return 2;
                }
            }
        }

        // M1 gap-convergence label params (per symbol; only meaningful for an
        // ml_alpha tab but validated whenever present, before --check-config
        // exits). horizon=0 disables M1; points=<1 would make every signal a
        // win. Reject malformed/out-of-range values rather than clamp silently.
        {
            double m1_horizon = 0.0;
            double m1_points  = 1.0;
            if (!strict_config_number(cfg.raw, pf + "ml_gap_horizon_ticks",
                                      0.0, m1_horizon) ||
                !strict_config_number(cfg.raw, pf + "ml_gap_label_points",
                                      1.0, m1_points) ||
                m1_horizon < 0.0 || m1_horizon > 100000.0 ||
                m1_points  < 1.0 || m1_points  > 100000.0) {
                std::printf("FATAL config: %sml_gap_horizon_ticks must be "
                            "0..100000 and %sml_gap_label_points must be "
                            "1..100000\n", pf.c_str(), pf.c_str());
                return 2;
            }
        }

        // M5 Kalman q/r (per symbol, point^2; both 0 = off). A negative or
        // non-finite noise variance is meaningless, so fail closed instead of
        // silently disabling smoothing or clamping.
        {
            double kq = 0.0, kr = 0.0;
            if (!strict_config_number(cfg.raw, pf + "kalman_q", 0.0, kq) ||
                !strict_config_number(cfg.raw, pf + "kalman_r", 0.0, kr) ||
                kq < 0.0 || kq > 1e18 || kr < 0.0 || kr > 1e18) {
                std::printf("FATAL config: %skalman_q/kalman_r must be finite "
                            "and 0..1e18 (0 = off)\n", pf.c_str());
                return 2;
            }
        }

        double confirm_ms = 0.0;
        double tp_money   = 0.0;
        double sl_money   = 0.0;
        if (!strict_config_number(cfg.raw, pf + "pair_confirm_ms", 0.0,
                                  confirm_ms) ||
            !strict_config_number(cfg.raw, pf + "pair_tp_money", 0.0,
                                  tp_money) ||
            !strict_config_number(cfg.raw, pf + "pair_sl_money", 0.0,
                                  sl_money)) {
            std::printf("FATAL config: %spair_confirm_ms/pair_tp_money/"
                        "pair_sl_money must be finite numbers\n", pf.c_str());
            return 2;
        }
        if (confirm_ms < 0.0 || confirm_ms > 600000.0 ||
            tp_money < 0.0 || sl_money < 0.0) {
            std::printf("FATAL config: %spair_confirm_ms must be 0..600000 "
                        "and pair_tp_money/pair_sl_money >= 0\n", pf.c_str());
            return 2;
        }
        // S13 slots/grid. Fail closed on malformed values like the other
        // pair keys; slots=1 + wait=0 + dd=0 is the exact legacy behaviour.
        double slots_d = 1.0;
        double wait_ms = 0.0;
        double slot_dd = 0.0;
        if (!strict_config_number(cfg.raw, pf + "pair_slots", 1.0, slots_d) ||
            !strict_config_number(cfg.raw, pf + "pair_slot_wait_ms", 0.0,
                                  wait_ms) ||
            !strict_config_number(cfg.raw, pf + "pair_slot_dd_points", 0.0,
                                  slot_dd)) {
            std::printf("FATAL config: %spair_slots/pair_slot_wait_ms/"
                        "pair_slot_dd_points must be finite numbers\n",
                        pf.c_str());
            return 2;
        }
        const double slots_r = std::round(slots_d);
        if (slots_r < 1.0 || slots_r > 8.0 || slots_r != slots_d) {
            std::printf("FATAL config: %spair_slots must be an integer "
                        "1..8\n", pf.c_str());
            return 2;
        }
        if (wait_ms < 0.0 || wait_ms > 600000.0) {
            std::printf("FATAL config: %spair_slot_wait_ms must be "
                        "0..600000\n", pf.c_str());
            return 2;
        }
        if (slot_dd < 0.0 || slot_dd > 1e9) {
            std::printf("FATAL config: %spair_slot_dd_points must be "
                        "0..1e9\n", pf.c_str());
            return 2;
        }
        PairSettings ps;
        ps.confirm_ns = static_cast<Nanos>(std::llround(confirm_ms * 1e6));
        ps.tp_money   = tp_money;
        ps.sl_money   = sl_money;
        ps.slots      = static_cast<int>(slots_r);
        ps.slot_wait_ns = static_cast<Nanos>(std::llround(wait_ms * 1e6));
        ps.slot_dd_points = slot_dd;
        pair_settings[nm] = ps;
    }

    // S7 Session Control: per-symbol equity-in-points drawdown setup. Parsed
    // before --check-config exits, so a bad percentage cannot hide until the
    // first signal arrives.
    struct SessionSetup {
        std::string               symbol;
        hft::SessionControlConfig cfg;
    };
    std::vector<SessionSetup> session_setups;
    session_setups.reserve(symbol_names.size());
    for (const auto& nm : symbol_names) {
        const std::string pf = nm + ".";
        double initial_pt = 0.0;
        double max_pct    = 0.0;
        if (!strict_config_number(cfg.raw, pf + "session_initial_balance_pt",
                                  cfg.session_initial_balance_pt,
                                  initial_pt) ||
            !strict_config_number(cfg.raw, pf + "session_max_drawdown_pct",
                                  cfg.session_max_drawdown_pct,
                                  max_pct)) {
            std::printf("FATAL config: %ssession_* must be finite numbers\n",
                        pf.c_str());
            return 2;
        }
        hft::SessionControlConfig scc{};
        scc.initial_balance_pt = initial_pt;
        scc.max_drawdown_pct   = max_pct;
        std::string session_error;
        if (!scc.validate(&session_error)) {
            std::printf("FATAL config: %s%s\n", pf.c_str(),
                        session_error.c_str());
            return 2;
        }
        if (cfg.exec_probe_enabled) {
            const double own_guard = lookup_num(
                cfg.raw, pf + "exec_guard_enabled",
                cfg.exec_guard_enabled ? 1.0 : 0.0);
            if (own_guard != 0.0) {
                std::printf("FATAL config: %sexec_guard_enabled is "
                            "own-trades mode; external probe needs it off\n",
                            pf.c_str());
                return 2;
            }
        }
        session_setups.push_back({nm, scc});
    }

    // S5 Execution Control external-provider probe. A dedicated EA listener
    // opens and immediately closes a minimum-lot Buy on a separate account;
    // the slower of the two execution times is compared with the threshold.
    // Own-trades mode (exec_guard_enabled) and external mode are exclusive.
    std::string exec_probe_symbol =
        cfg.exec_probe_symbol.empty() ? symbol_names.front()
                                      : cfg.exec_probe_symbol;
    if (cfg.exec_probe_enabled) {
        if (cfg.exec_guard_enabled) {
            std::printf(
                "FATAL config: exec_guard_enabled is own-trades Execution "
                "Control; disable it when exec_probe_enabled=1\n");
            return 2;
        }
        if (cfg.exec_probe_port == 0) {
            std::printf("FATAL config: exec_probe_port must be 1..65535 "
                        "when exec_probe_enabled=1\n");
            return 2;
        }
        if (exec_probe_symbol.size() >= sizeof(OrderRequest::symbol)) {
            std::printf("FATAL config: exec_probe_symbol '%s' is too long "
                        "(max 11)\n", exec_probe_symbol.c_str());
            return 2;
        }
        const double probe_lots = cfg.exec_probe_lot * LOT_SCALE;
        if (!std::isfinite(cfg.exec_probe_lot) || cfg.exec_probe_lot <= 0.0 ||
            !std::isfinite(probe_lots) || probe_lots < 1.0 ||
            probe_lots > 1.0e7) {
            std::printf("FATAL config: exec_probe_lot must be a finite "
                        "0.01..100000 lot multiple\n");
            return 2;
        }
        if (cfg.exec_probe_threshold_ms <= 0 ||
            cfg.exec_probe_threshold_ms > 600000) {
            std::printf("FATAL config: exec_probe_threshold_ms must be "
                        "1..600000\n");
            return 2;
        }
        if (!std::isfinite(cfg.exec_probe_period_sec) ||
            cfg.exec_probe_period_sec < 1.0 ||
            cfg.exec_probe_period_sec > 3600.0) {
            std::printf("FATAL config: exec_probe_period_sec must be "
                        "1..3600\n");
            return 2;
        }
        const double period_ms = cfg.exec_probe_period_sec * 1000.0;
        if (!std::isfinite(cfg.exec_probe_timeout_ms) ||
            cfg.exec_probe_timeout_ms <
                static_cast<double>(cfg.exec_probe_threshold_ms) ||
            cfg.exec_probe_timeout_ms > 600000.0 ||
            cfg.exec_probe_timeout_ms > period_ms) {
            std::printf("FATAL config: exec_probe_timeout_ms must be "
                        ">= threshold and <= period_ms (max 600000)\n");
            return 2;
        }
        const auto port_in_csv = [](const std::string& csv,
                                    unsigned port) noexcept {
            for (const auto& item : split_list(csv)) {
                const unsigned value = static_cast<unsigned>(
                    std::strtoul(item.c_str(), nullptr, 10));
                if (value == port) return true;
            }
            return false;
        };
        const unsigned pp = static_cast<unsigned>(cfg.exec_probe_port);
        const bool port_clash =
            pp == static_cast<unsigned>(cfg.ea_port) ||
            pp == static_cast<unsigned>(cfg.ea_port_b) ||
            pp == static_cast<unsigned>(cfg.slow_tcp_port) ||
            pp == static_cast<unsigned>(cfg.legb_tcp_port) ||
            (cfg.metrics_port != 0 &&
             pp == static_cast<unsigned>(cfg.metrics_port)) ||
            port_in_csv(cfg.extra_ea_ports, pp) ||
            port_in_csv(cfg.fanout_ea_ports, pp) ||
            port_in_csv(cfg.extra_feed_ports, pp);
        if (port_clash) {
            std::printf("FATAL config: exec_probe_port %u already used by "
                        "another listener\n", pp);
            return 2;
        }
    }

    // S2: derive the active provider roles from the venue wiring validated
    // above. The legacy keys remain authoritative; this step only maps them to
    // stable provider handles plus the metadata used by Start and diagnostics.
    ProviderBuildInput provider_input;
    provider_input.symbols = symbol_names;
    const auto add_provider_venue =
        [](std::vector<std::uint32_t>& ids, std::uint32_t id) {
            if (id != 0 &&
                std::find(ids.begin(), ids.end(), id) == ids.end())
                ids.push_back(id);
        };
    const bool provider_twoleg = cfg.mode == "twoleg";
    if (provider_twoleg) {
        add_provider_venue(provider_input.feed_venues, cfg.slow_venue_id);
        add_provider_venue(provider_input.feed_venues, cfg.legb_venue_id);
    } else {
        add_provider_venue(provider_input.feed_venues, cfg.fast_venue_id);
        add_provider_venue(provider_input.feed_venues, cfg.slow_venue_id);
    }
    for (std::size_t i = 0; i < extra_feed_list.size(); ++i) {
        const int port = std::atoi(extra_feed_list[i].c_str());
        if (port > 0)
            add_provider_venue(provider_input.feed_venues,
                               static_cast<std::uint32_t>(4 + i));
    }
    for (const auto& id : signal_ids)
        add_provider_venue(provider_input.feed_venues, id);
    for (const auto& [nm, specs] : multi_specs) {
        (void)nm;
        for (const auto& spec : specs)
            add_provider_venue(provider_input.feed_venues, spec.venue_id);
    }
    for (const auto& [nm, hp] : hidden_plans) {
        (void)nm;
        add_provider_venue(provider_input.feed_venues, hp.fast_venue);
        add_provider_venue(provider_input.feed_venues, hp.primary_venue);
        add_provider_venue(provider_input.feed_venues, hp.hedge_venue);
    }

    // SLOW roles are the venues an engine actually executes on. FAST roles are
    // the reference feeds those engines actually read. A venue such as broker
    // B can therefore be SLOW in a TwoLeg config and FAST in the legacy
    // one-leg-through-broker-B config without ever being registered twice.
    bool provider_has_fast_reference = false;
    for (const auto& nm : symbol_names) {
        const auto stypes = split_list(
            lookup_str(cfg.raw, nm + ".engines", cfg.strategy));
        const auto venues = split_list(
            lookup_str(cfg.raw, nm + ".engine_venues", ""));
        for (std::size_t j = 0; j < stypes.size(); ++j) {
            // Reject retired / non-cross-venue strategy types at config
            // validation time so --check-config catches them (previously this
            // only failed when the engine built the strategy at start).
            const std::string& st = stypes[j];
            if (st == "meanrev" || st == "rangefade" || st == "microrev" ||
                st == "vwaprev" || st == "imbalance" || st == "hidden") {
                std::printf("FATAL config: %s.engines='%s' is retired (does "
                            "not exploit a cross-venue price difference). Use "
                            "'momentum' (fast vs slow) or 'twoleg' (A vs B).\n",
                            nm.c_str(), st.c_str());
                return 2;
            }
            if (st == "ml_alpha") {
                std::printf("FATAL config: %s.engines='ml_alpha' is retired as "
                            "an entry strategy. Use momentum/twoleg and attach "
                            "ML via %s.ml_gate_model.\n",
                            nm.c_str(), nm.c_str());
                return 2;
            }
            if (st == "leadlag_persistence" &&
                !cfg.leadlag_persistence_enabled) {
                std::printf("FATAL config: %s.engines='leadlag_persistence' "
                            "requires leadlag_persistence_enabled=true\n",
                            nm.c_str());
                return 2;
            }
            if (st != "momentum" && st != "twoleg" && st != "multileg" &&
                st != "leadlag" && st != "leadlag_persistence") {
                std::printf("FATAL config: %s.engines='%s' is not a known "
                            "strategy (use momentum|twoleg|multileg|leadlag|"
                            "leadlag_persistence).\n",
                            nm.c_str(), st.c_str());
                return 2;
            }
            std::uint32_t trade_venue = cfg.slow_venue_id;
            if (j < venues.size()) {
                char* end = nullptr;
                const unsigned long parsed =
                    std::strtoul(venues[j].c_str(), &end, 10);
                if (end == nullptr || *end != '\0' || parsed == 0 ||
                    parsed > 0xFFFFFFFFUL) {
                    std::printf("FATAL config: %s.engine_venues entry "
                                "'%s' is not a venue id\n",
                                nm.c_str(), venues[j].c_str());
                    return 2;
                }
                trade_venue = static_cast<std::uint32_t>(parsed);
            }
            add_provider_venue(provider_input.slow, trade_venue);
            if (stypes[j] == "momentum" || stypes[j] == "leadlag" ||
                stypes[j] == "leadlag_persistence")
                provider_has_fast_reference = true;
        }
    }
    if (provider_has_fast_reference || !cfg.fast_venues.empty()) {
        for (const auto id : multi_fast_ids)
            add_provider_venue(provider_input.fast, id);
    }
    for (const auto& id : signal_ids)
        add_provider_venue(provider_input.signal, id);
    for (const auto& [nm, hp] : hidden_plans) {
        (void)nm;
        if (std::find(provider_input.slow.begin(), provider_input.slow.end(),
                      hp.fast_venue) == provider_input.slow.end())
            add_provider_venue(provider_input.fast, hp.fast_venue);
    }

    if (cfg.order_venue == "ea") {
        const auto extra_ea_list = split_list(cfg.extra_ea_ports);
        if (cfg.ea_port > 0)
            add_provider_venue(provider_input.execution_venues,
                               cfg.slow_venue_id);
        if (provider_twoleg && cfg.ea_port_b > 0)
            add_provider_venue(provider_input.execution_venues,
                               cfg.legb_venue_id);
        for (std::size_t i = 0; i < extra_feed_list.size(); ++i) {
            if (i >= extra_ea_list.size()) break;
            if (std::atoi(extra_feed_list[i].c_str()) > 0 &&
                std::atoi(extra_ea_list[i].c_str()) > 0)
                add_provider_venue(provider_input.execution_venues,
                                   static_cast<std::uint32_t>(4 + i));
        }
    } else {
        for (const auto id : provider_input.slow)
            add_provider_venue(provider_input.execution_venues, id);
    }
    ProviderRegistry provider_registry;
    std::string provider_error;
    if (!build_provider_registry(cfg, provider_input, provider_registry,
                                 &provider_error)) {
        std::printf("FATAL config: %s\n", provider_error.c_str());
        return 2;
    }

    // --check-config: print the effective setup and exit before any socket,
    // thread or journal is opened. Never prints passwords.
    if (check_config) {
        std::printf("check-config: %s\n",
                    cfg_loaded ? "OK (config file loaded)" : "FAIL (defaults)");
        std::printf("  cwd        : %s\n", cwd.c_str());
        std::printf("  config     : %s\n", cfg_path.c_str());
        if (!risk_guard_path.empty())
            std::printf("  risk       : defaults + risk_guard.ini\n");
        else
            std::printf("  risk       : defaults (no risk_guard.ini)\n");
        std::printf("  mode       : %s\n", cfg.mode.c_str());
        std::printf("  order venue: %s (%s)\n", cfg.order_venue.c_str(),
                    cfg.cfix_password.empty() ? "no password" : "password present");
        std::printf("  symbols    : %s | point=%.5f lot=%.2f\n",
                    cfg.symbols.c_str(), cfg.point, cfg.lot);
        // Poin 1 step 1c: schema-driven scalar validation (range/enum) from the
        // central table. Same bounds the ad-hoc checks enforce; a violation is
        // fatal (exit 2) so the contract is unchanged.
        for (const auto& v : hft::validate_cfg_scalars(cfg.raw)) {
            std::printf("  FATAL config: %s %s\n", v.key.c_str(),
                        v.message.c_str());
            return 2;
        }
        {
            const auto unknown =
                hft::lint_unknown_config_keys(cfg.raw, symbol_names);
            if (!unknown.empty()) {
                std::printf("  WARN unknown config key(s):");
                std::size_t shown = 0;
                for (const auto& k : unknown) {
                    if (shown++ >= 12) { std::printf(" …"); break; }
                    std::printf(" %s", k.c_str());
                }
                std::printf("\n");
            }
        }
        std::printf("  symbol sel : %s | wire A=%s wire B=%s\n",
                    canonical_symbol.c_str(),
                    wire_a.empty() ? "-" : wire_a.c_str(),
                    wire_b.empty() ? "-" : wire_b.c_str());
        std::printf("  fast       : venue=%u %s replay=%s udp=%u group=%s dpdk=%d\n",
                    static_cast<unsigned>(cfg.fast_venue_id),
                    cfg.fast_venue_name.c_str(), cfg.fast_replay_path.c_str(),
                    static_cast<unsigned>(cfg.fast_udp_port),
                    cfg.fast_udp_group.c_str(), cfg.dpdk_port);
        std::printf("  slow       : venue=%u %s udp=%u tcp=%u | ea A=%u "
                    "B(tcp=%u ea=%u)\n",
                    static_cast<unsigned>(cfg.slow_venue_id),
                    cfg.slow_venue_name.c_str(),
                    static_cast<unsigned>(cfg.slow_udp_port),
                    static_cast<unsigned>(cfg.slow_tcp_port),
                    static_cast<unsigned>(cfg.ea_port),
                    static_cast<unsigned>(cfg.legb_tcp_port),
                    static_cast<unsigned>(cfg.ea_port_b));
        std::printf("  cfix       : host=%s quote=%u trade=%u sender=%s target=%s "
                    "user=%s sub=%s symbol=%s chunk=%d discover=%s security_list=%s\n",
                    cfg.cfix_host.c_str(),
                    static_cast<unsigned>(cfg.cfix_quote_port),
                    static_cast<unsigned>(cfg.cfix_trade_port),
                    cfg.cfix_sender_comp_id.c_str(),
                    cfg.cfix_target_comp_id.c_str(), cfg.cfix_username.c_str(),
                    cfg.cfix_sender_sub_id.c_str(),
                    cfg.cfix_symbol.c_str(), cfg.cfix_chunk,
                    cfg.cfix_discover ? "yes" : "no",
                    cfg.cfix_security_list ? "yes" : "no");
        const std::string fix_logs =
            cfg.fix_log_enabled ? "on dir=" + cfg.fix_log_dir : "off";
        std::printf("  fix tls    : hftfeed=%s/%s quote=%s/%s trade=%s/%s "
                    "orderfix=%s/%s logs=%s\n",
                    cfg.hftfeed_ssl ? "on" : "off", cfg.hftfeed_tls.c_str(),
                    cfg.cfix_quote_ssl ? "on" : "off",
                    cfg.cfix_quote_tls.c_str(),
                    cfg.cfix_trade_ssl ? "on" : "off",
                    cfg.cfix_trade_tls.c_str(),
                    cfg.orderfix_ssl ? "on" : "off",
                    cfg.orderfix_tls.c_str(), fix_logs.c_str());
        if (mt5_a_loaded)
            std::printf("  profile A  : mt5=%s feeder=%u executor=%u\n",
                        mt5_a_profile.name.c_str(),
                        static_cast<unsigned>(mt5_a_profile.feeder_port),
                        static_cast<unsigned>(mt5_a_profile.executor_port));
        if (mt5_b_loaded)
            std::printf("  profile B  : mt5=%s feeder=%u executor=%u\n",
                        mt5_b_profile.name.c_str(),
                        static_cast<unsigned>(mt5_b_profile.feeder_port),
                        static_cast<unsigned>(mt5_b_profile.executor_port));
        if (mt4_a_loaded)
            std::printf("  profile A  : mt4=%s feeder=%u executor=%u\n",
                        mt4_a_profile.name.c_str(),
                        static_cast<unsigned>(mt4_a_profile.feeder_port),
                        static_cast<unsigned>(mt4_a_profile.executor_port));
        if (mt4_b_loaded)
            std::printf("  profile B  : mt4=%s feeder=%u executor=%u\n",
                        mt4_b_profile.name.c_str(),
                        static_cast<unsigned>(mt4_b_profile.feeder_port),
                        static_cast<unsigned>(mt4_b_profile.executor_port));
        if (ctrade_loaded)
            std::printf("  profile FIX: ctrade=%s host=%s port=%u sender=%s "
                        "target=%s sub=%s password=%s\n",
                        ctrade_profile.name.c_str(),
                        ctrade_profile.host.c_str(),
                        static_cast<unsigned>(ctrade_profile.port),
                        ctrade_profile.sender_comp_id.c_str(),
                        ctrade_profile.target_comp_id.c_str(),
                        ctrade_profile.sender_sub_id.c_str(),
                        ctrade_profile.password.empty() ? "missing"
                                                          : "present");
        std::printf("  strategy   : %s stale=%.1fs signal_mode=%d "
                    "commission=%.2f runtime=%ds cooldown=%ds microprice=%s "
                    "algo=%s\n",
                    cfg.strategy.c_str(), cfg.stale_limit_sec, cfg.signal_mode,
                    cfg.commission_points, cfg.max_runtime_sec,
                    cfg.startup_cooldown_sec,
                    cfg.use_microprice ? "yes" : "no",
                    cfg.algo_execution.empty() ? "off" : cfg.algo_execution.c_str());
        // Per-symbol price increment: the trading math resolves "<SYM>.point"
        // (fallback cfg.point). Print each so a mis-scaled multi-asset config
        // is visible in --check-config, not just in the trade log. A symbol
        // that inherits the global point while others override is called out.
        {
            std::string inherited;
            bool point_invalid = false;
            for (const auto& nm : symbol_names) {
                const std::string key = nm + ".point";
                const bool has_override = lookup_str(cfg.raw, key, "") != "";
                const double pt = lookup_num(cfg.raw, key, cfg.point);
                std::printf("  symbol pt  : %-8s point=%.8f (%s)\n",
                            nm.c_str(), pt,
                            has_override ? "config" : "global default");
                if (hft::resolve_symbol_point_px(pt) <= 0) {
                    std::printf("  FATAL config: %s.point must be > 0 and <= 1 "
                                "(got %g)\n", nm.c_str(), pt);
                    point_invalid = true;
                }
                // Per-symbol TP/SL bracket ("<SYM>.tp_points"/".sl_points"),
                // defaulting to the global cfg.tp_points/cfg.sl_points.
                const double tp = lookup_num(cfg.raw, nm + ".tp_points",
                                             cfg.tp_points);
                const double sl = lookup_num(cfg.raw, nm + ".sl_points",
                                             cfg.sl_points);
                std::printf("  symbol tpsl: %-8s tp=%.2f sl=%.2f\n",
                            nm.c_str(), tp, sl);
                if (!std::isfinite(tp) || tp < 0.0 || tp > 1e6 ||
                    !std::isfinite(sl) || sl < 0.0 || sl > 1e6) {
                    std::printf("  FATAL config: %s tp_points/sl_points must "
                                "be finite and in 0..1000000\n", nm.c_str());
                    point_invalid = true;
                }
                // P3 per-symbol behavior knobs, all overrideable. Printed so
                // the contract is observable and a bad value fails the gate.
                const double exit_dev = lookup_num(
                    cfg.raw, nm + ".exit_dev_points", 5.0);
                const double window = lookup_num(
                    cfg.raw, nm + ".window", 20.0);
                const double slots = lookup_num(
                    cfg.raw, nm + ".pair_slots", 1.0);
                const std::string otype = lookup_str(
                    cfg.raw, nm + ".entry_order_type", cfg.entry_order_type);
                const double ooffset = lookup_num(
                    cfg.raw, nm + ".entry_limit_offset_points",
                    cfg.entry_limit_offset_points);
                std::printf("  symbol exec: %-8s type=%-8s off=%.2f "
                            "exit_dev=%.0f win=%.0f slots=%.0f\n",
                            nm.c_str(), otype.c_str(), ooffset, exit_dev,
                            window, slots);
                const double lot = lookup_num(cfg.raw, nm + ".lot", cfg.lot);
                const long long lot_micro =
                    std::llround(lot * LOT_SCALE);
                const double lot_round_trip =
                    static_cast<double>(lot_micro) /
                    static_cast<double>(LOT_SCALE);
                const Lots lot_cap =
                    limits.for_symbol(nm).max_position_micro;
                if (!std::isfinite(lot) || lot_micro <= 0 ||
                    std::fabs(lot - lot_round_trip) > 1e-9) {
                    std::printf("  FATAL config: %s.lot must be a positive "
                                "0.01 step\n", nm.c_str());
                    point_invalid = true;
                } else if (lot_cap > 0 && lot_micro > lot_cap) {
                    std::printf("  FATAL config: %s.lot (%lld micro) exceeds "
                                "risk max_position_per_symbol (%lld micro)\n",
                                nm.c_str(), static_cast<long long>(lot_micro),
                                static_cast<long long>(lot_cap));
                    point_invalid = true;
                }
                if (!std::isfinite(exit_dev) || exit_dev < 0.0 ||
                    exit_dev > 1e6 || !std::isfinite(window) ||
                    window < 0.0 || window > 1e6 ||
                    !std::isfinite(ooffset) || ooffset < 0.0 ||
                    ooffset > 1e6 || std::round(slots) < 1.0 ||
                    std::round(slots) > 8.0 || std::round(slots) != slots) {
                    std::printf("  FATAL config: %s exit_dev_points/window/"
                                "entry_limit_offset_points/pair_slots out of "
                                "range\n", nm.c_str());
                    point_invalid = true;
                }
                if (otype != "market" && otype != "limit" && otype != "stop" &&
                    otype != "postonly") {
                    std::printf("  FATAL config: %s entry_order_type must be "
                                "market|limit|stop|postonly (got '%s')\n",
                                nm.c_str(), otype.c_str());
                    point_invalid = true;
                }
                // E1: per-symbol A3/A4 exit knobs (must match the engine-init
                // gate so --check-config enforces the same contract).
                const double cgap = lookup_num(
                    cfg.raw, nm + ".close_gap_points", cfg.close_gap_points);
                const double cgap_delay = lookup_num(
                    cfg.raw, nm + ".close_gap_start_delay_ms",
                    cfg.close_gap_start_delay_ms);
                const bool use_cgap = lookup_num(
                    cfg.raw, nm + ".use_close_gap",
                    cfg.use_close_gap ? 1.0 : 0.0) != 0.0;
                const double ou_theta = lookup_num(
                    cfg.raw, nm + ".ou_theta", 0.0);
                const std::string anchor = lookup_str(
                    cfg.raw, nm + ".tp_sl_anchor", cfg.tp_sl_anchor);
                std::printf("  symbol exit: %-8s cgap=%s pts=%.1f delay=%.0f "
                            "anchor=%s\n", nm.c_str(),
                            use_cgap ? "on" : "off", cgap, cgap_delay,
                            anchor.c_str());
                if (!std::isfinite(cgap) || cgap < 0.0 || cgap > 1e6 ||
                    !std::isfinite(cgap_delay) || cgap_delay < 0.0 ||
                    cgap_delay > 600000.0) {
                    std::printf("  FATAL config: %s close_gap_points/"
                                "close_gap_start_delay_ms out of range\n",
                                nm.c_str());
                    point_invalid = true;
                }
                if (!std::isfinite(ou_theta) || ou_theta < 0.0 ||
                    ou_theta > 1e6) {
                    std::printf("  FATAL config: %s.ou_theta must be "
                                "0..1e6 (1/ms; 0 = off)\n", nm.c_str());
                    point_invalid = true;
                }
                if (anchor != "entry" && anchor != "signal") {
                    std::printf("  FATAL config: %s.tp_sl_anchor must be entry "
                                "or signal (got '%s')\n", nm.c_str(),
                                anchor.c_str());
                    point_invalid = true;
                } else if (anchor == "signal" && cfg.order_venue != "ea") {
                    std::printf("  FATAL config: %s.tp_sl_anchor=signal requires "
                                "order_venue=ea (position journal)\n",
                                nm.c_str());
                    point_invalid = true;
                }
                if (use_cgap && cfg.mode == "twoleg" &&
                    std::round(slots) > 1.0) {
                    std::printf("  FATAL config: %s.use_close_gap with "
                                "pair_slots>1 is not supported; set "
                                "pair_slots=1\n", nm.c_str());
                    point_invalid = true;
                }
                if (!has_override) {
                    if (!inherited.empty()) inherited += ",";
                    inherited += nm;
                }
            }
            if (!inherited.empty() &&
                symbol_names.size() > 1) {
                std::printf("  WARN multi-asset: %s inherit global point=%.8f; "
                            "set <SYM>.point per asset class\n",
                            inherited.c_str(), cfg.point);
            }
            if (point_invalid) return 2;
        }
        for (const auto& [nm, specs] : multi_specs) {
            std::string legs;
            for (const auto& s : specs) {
                if (!legs.empty()) legs.push_back(',');
                legs += std::to_string(s.venue_id);
                if (s.price_multiplier != 1.0) {
                    legs.push_back('x');
                    legs += std::to_string(s.price_multiplier);
                }
            }
            std::printf("  multileg   : %s venues=%s confirm=%.0fms\n",
                        nm.c_str(), legs.c_str(),
                        static_cast<double>(multi_confirm_ns[nm]) / 1e6);
            const std::string contracts_src = lookup_str(
                cfg.raw, nm + ".venue_contract_sizes",
                lookup_str(cfg.raw, "venue_contract_sizes", ""));
            if (!contracts_src.empty())
                std::printf("  contracts  : %s venues=%s strategy_point=%.8f\n",
                            nm.c_str(), contracts_src.c_str(),
                            lookup_num(cfg.raw, nm + ".point", cfg.point));
        }
        for (const auto& nm : symbol_names) {
            if (multi_specs.count(nm) != 0) continue;
            const std::string contracts_src = lookup_str(
                cfg.raw, nm + ".venue_contract_sizes",
                lookup_str(cfg.raw, "venue_contract_sizes", ""));
            if (!contracts_src.empty())
                std::printf("  contracts  : %s venues=%s strategy_point=%.8f\n",
                            nm.c_str(), contracts_src.c_str(),
                            lookup_num(cfg.raw, nm + ".point", cfg.point));
        }
        for (const auto& [nm, hp] : hidden_plans) {
            std::printf("  hidden     : %s fast=%u primary=%u hedge=%u "
                        "release=%.0fms\n",
                        nm.c_str(), static_cast<unsigned>(hp.fast_venue),
                        static_cast<unsigned>(hp.primary_venue),
                        static_cast<unsigned>(hp.hedge_venue),
                        static_cast<double>(hp.release_ns) / 1e6);
        }
        for (const auto& [nm, ps] : pair_settings) {
            if (ps.confirm_ns == 0 && ps.tp_money == 0.0 &&
                ps.sl_money == 0.0 && ps.slots == 1 &&
                ps.slot_wait_ns == 0 && ps.slot_dd_points == 0.0)
                continue;
            std::printf("  pair %-9s: confirm=%.0fms moneyTP=%.2f "
                        "moneySL=%.2f slots=%d wait=%.0fms "
                        "slotDD=%.1fpt\n",
                        nm.c_str(),
                        static_cast<double>(ps.confirm_ns) / 1e6,
                        ps.tp_money, ps.sl_money, ps.slots,
                        static_cast<double>(ps.slot_wait_ns) / 1e6,
                        ps.slot_dd_points);
        }
        if (!strategy_override_values.empty()) {
            std::printf("  override   : %zu key(s) from %s\n",
                        strategy_override_values.size(),
                        strategy_override_path.c_str());
            for (const auto& [key, value] : strategy_override_values)
                std::printf("               %s = %s\n", key.c_str(),
                            value.c_str());
        }
        if (!risk_guard_path.empty())
            std::printf("  risk guard : %zu key(s) from %s\n",
                        risk_guard_count, risk_guard_path.c_str());
        std::printf("  entry      : type=%s offset=%.2f | exec_guard=%s "
                    "(%dms %d/%d) slip_guard=%s (%.1fpts %d/%d)\n",
                    cfg.entry_order_type.c_str(), cfg.entry_limit_offset_points,
                    cfg.exec_guard_enabled ? "on" : "off",
                    cfg.exec_guard_threshold_ms, cfg.exec_guard_max_total,
                    cfg.exec_guard_max_consecutive,
                    cfg.slip_guard_enabled ? "on" : "off",
                    cfg.slip_guard_points, cfg.slip_guard_max_total,
                    cfg.slip_guard_max_consecutive);
        std::printf("  hold       : min=%.0fs rand=%.0f..%.0fs clock=%.0fms\n",
                    cfg.min_hold_sec, cfg.random_close_from_sec,
                    cfg.random_close_to_sec, cfg.max_clock_offset_ms);
        if (cfg.schedule.enabled) {
            std::printf("  schedule   : %s window=%02d:%02d-%02d:%02d %s "
                        "days=0x%02X news=%u holidays=%u close_all=%s\n",
                        hft::schedule_state_text(hft::schedule_state_at(
                            cfg.schedule, hft::now_ns())),
                        cfg.schedule.start_min / 60,
                        cfg.schedule.start_min % 60,
                        cfg.schedule.end_min / 60,
                        cfg.schedule.end_min % 60,
                        hft::schedule_zone_text(cfg.schedule.zone),
                        static_cast<unsigned>(cfg.schedule.days_mask),
                        static_cast<unsigned>(cfg.schedule.news_count),
                        static_cast<unsigned>(cfg.schedule.holiday_count),
                        cfg.schedule_close_all ? "on" : "off");
        } else {
            std::printf("  schedule   : off (entries only use the other "
                        "gates)\n");
        }
        for (const auto& profile : cfg.schedule_profiles) {
            std::printf("  sched[%-5s]: %s window=%02d:%02d-%02d:%02d %s "
                        "days=0x%02X news=%u holidays=%u close_all=%s\n",
                        profile.name.c_str(),
                        hft::schedule_state_text(hft::schedule_state_at(
                            profile.schedule, hft::now_ns())),
                        profile.schedule.start_min / 60,
                        profile.schedule.start_min % 60,
                        profile.schedule.end_min / 60,
                        profile.schedule.end_min % 60,
                        hft::schedule_zone_text(profile.schedule.zone),
                        static_cast<unsigned>(profile.schedule.days_mask),
                        static_cast<unsigned>(
                            profile.schedule.news_count),
                        static_cast<unsigned>(
                            profile.schedule.holiday_count),
                        profile.schedule.close_all ? "on" : "off");
        }
        if (!cfg.schedule_profiles.empty())
            std::printf("  sched      : %zu named profile(s); a tab links "
                        "via its preset scheduler field\n",
                        cfg.schedule_profiles.size());
        std::printf("  emergency  : reconcile=%.1fs resume=%.1fs%s\n",
                    cfg.emergency_reconciler_sec,
                    cfg.emergency_resume_sec,
                    cfg.emergency_reconciler_sec <= 0.0
                        ? " (off)"
                        : (cfg.fanout_ea_ports.empty()
                               ? ""
                               : " (off: account fanout)"));
        if (cfg.exec_probe_enabled)
            std::printf("  exec probe : external :%u %s lot=%.2f "
                        "threshold=%dms period=%.0fs timeout=%.0fms "
                        "magic=%u\n",
                        static_cast<unsigned>(cfg.exec_probe_port),
                        exec_probe_symbol.c_str(), cfg.exec_probe_lot,
                        cfg.exec_probe_threshold_ms,
                        cfg.exec_probe_period_sec,
                        cfg.exec_probe_timeout_ms, cfg.exec_probe_magic);
        for (const auto& setup : session_setups) {
            if (setup.cfg.enabled())
                std::printf("  session %-7s: initial=%.0fpt maxDD=%.1f%% "
                            "(new entries stop until restart)\n",
                            setup.symbol.c_str(),
                            setup.cfg.initial_balance_pt,
                            setup.cfg.max_drawdown_pct);
        }
        std::printf("  smart close : %s pct=%.0f%% adjust_tpsl=%s\n",
                    cfg.smart_close_enabled ? "on" : "off",
                    cfg.smart_close_slippage_pct,
                    cfg.smart_close_adjust_tpsl ? "on" : "off");
        std::printf("  protect sl  : %s (SL bypasses min-hold)\n",
                    cfg.protect_sl_from_hold ? "on" : "off");
        std::printf("  exit spread : %s (hold TP/gap while spread wide)\n",
                    cfg.use_exit_spread_gate ? "on" : "off");
        std::printf("  close gap   : %s points=%.1f delay=%dms anchor=%s\n",
                    cfg.use_close_gap ? "on" : "off", cfg.close_gap_points,
                    cfg.close_gap_start_delay_ms, cfg.tp_sl_anchor.c_str());
        std::printf("  broker tpsl : %s tp_pad=%.1f sl_pad=%.1f "
                    "breakeven=%.1f trail=%.1f step=%.1f throttle=%dms\n",
                    cfg.broker_tp_sl_enabled ? "on" : "off",
                    cfg.broker_tp_pad_points, cfg.broker_sl_pad_points,
                    cfg.breakeven_points, cfg.trailing_points,
                    cfg.trailing_step_points, cfg.protect_throttle_ms);
        if (multi_fast_ids.size() > 1 || !signal_ids.empty()) {
            std::string refs;
            for (const auto v : multi_fast_ids) {
                if (!refs.empty()) refs.push_back(',');
                refs += std::to_string(v);
            }
            std::string sigs;
            for (const auto v : signal_ids) {
                if (!sigs.empty()) sigs.push_back(',');
                sigs += std::to_string(v);
            }
            std::printf(
                "  references : fast=%s signal=%s exec=%u\n",
                refs.c_str(), sigs.empty() ? "-" : sigs.c_str(),
                cfg.slow_venue_id);
        }
        std::printf("  provider reg: %zu entries (%zu live, %zu quoted)\n",
                    provider_registry.size(),
                    provider_registry.live_count(),
                    provider_registry.quoted_live_count());
        for (const auto& provider : provider_registry.entries()) {
            std::string served;
            for (const auto& symbol : provider->spec().symbols) {
                if (!served.empty()) served.push_back(',');
                served += symbol;
            }
            const std::string map = provider->spec().symbol_map.empty()
                                        ? "-"
                                        : provider->spec().symbol_map;
            std::printf("  provider   : %-8s v%-3u %-16s connector=%-12s "
                        "policy=%-10s map=%s symbols=%s%s\n",
                        provider->role_name(),
                        static_cast<unsigned>(provider->venue_id()),
                        provider->spec().name.c_str(),
                        provider->spec().connector_type.c_str(),
                        provider->spec().exec_policy.c_str(), map.c_str(),
                        served.c_str(),
                        provider->live() ? "" : " (metadata-only)");
        }
        std::printf("  instance   : dir=%s autoload=%s autosave=%s "
                    "max=%d found=%zu\n",
                    cfg.preset_dir.empty() ? "-" : cfg.preset_dir.c_str(),
                    cfg.preset_autoload ? "on" : "off",
                    cfg.preset_autosave ? "on" : "off",
                    cfg.max_instances, loaded_presets.size());
        for (const auto& item : loaded_presets) {
            std::printf("  preset     : %-24s %-8s %-7s v%-3u state=%s%s\n",
                        item.preset.instance.c_str(),
                        item.preset.strategy.c_str(),
                        item.preset.symbol.c_str(),
                        static_cast<unsigned>(item.preset.trade_venue),
                        item.preset.state.c_str(),
                        item.preset.can_rebuild_live()
                            ? ""
                            : " (state-only: pair strategy)");
        }
        for (const auto& [sym, gc] : gap_configs) {
            std::printf(
                "  gap %-7s: autoshift=%d method=%d win=%d/%dms "
                "wait=%d shift=%+0.1f/%+0.1f avg=%d "
                "fast<=%.1f slow<=%.1f avgFast<=%.1f avgSlow<=%.1f "
                "exit=%.1f/%.1f avgExit=%.1f/%.1f\n",
                sym.c_str(), static_cast<int>(gc.auto_shift),
                static_cast<int>(gc.auto_shift_method),
                gc.auto_shift_ticks, gc.auto_shift_ms,
                gc.shift_wait_filled ? 1 : 0,
                gc.shift_bid_points, gc.shift_ask_points,
                gc.avg_spread_ticks,
                gc.max_fast_spread_points,
                gc.max_slow_spread_points,
                gc.max_avg_fast_spread_points,
                gc.max_avg_slow_spread_points,
                gc.exit_max_fast_spread_points,
                gc.exit_max_slow_spread_points,
                gc.exit_max_avg_fast_spread_points,
                gc.exit_max_avg_slow_spread_points);
            std::printf(
                "              coef>=%.2f/%d gapFast>=%.1f/%d "
                "tps>=%.2f/%dms confirm=%dms/%.1f "
                "slowJump=%.1f/%dms bad=%d freeze=%dms\n",
                gc.min_fast_coef, gc.fast_coef_period,
                gc.min_gap_fast_points, gc.gap_fast_ticks,
                gc.min_tps, gc.tps_window_ms,
                gc.gap_confirm_ms, gc.gap_confirm_points,
                gc.slow_jump_points, gc.slow_jump_ms,
                gc.bad_data_limit, gc.freeze_ms);
        }
        for (const auto& sym : symbol_names) {
            const auto ep_it = exec_policies.find(sym);
            if (ep_it == exec_policies.end()) continue;
            const auto& ep = ep_it->second;
            std::printf(
                "  exec %-7s: policy=%s magic=%u comment='%s' "
                "fill=%s dev=%u ttl=%ums open=%s/%0.1f "
                "close=market placed=expert\n",
                sym.c_str(), ep.enabled ? "on" : "off",
                static_cast<unsigned>(ep.magic),
                ep.comment.empty() ? "-" : ep.comment.c_str(),
                hft::fill_policy_name(ep.fill),
                static_cast<unsigned>(ep.deviation_points),
                static_cast<unsigned>(ep.pending_ttl_ms),
                ep.open_type.c_str(), ep.open_offset_points);
        }
        const char* volume_mode =
            cfg.volume_risk_pct > 0.0
                ? "risk"
                : (cfg.volume_equity_divider > 0.0 ? "equity" : "fixed");
        std::printf("  volume     : %s fixed=%.2f risk=%.2f%% "
                    "divider=%.0f equity=%.2f min=%.2f max=%.2f "
                    "step=%.2f ntrades=%d%s\n",
                    volume_mode, cfg.lot, cfg.volume_risk_pct,
                    cfg.volume_equity_divider, cfg.account_equity,
                    cfg.volume_min_lots, cfg.volume_max_lots,
                    cfg.volume_step_lots, cfg.ntrades,
                    cfg.mode == "twoleg" && cfg.ntrades > 1
                        ? " (twoleg keeps 1 pair/signal)"
                        : "");
        std::printf("  trace      : %s dir=%s quotes_csv=%s window=%.0fms\n",
                    cfg.trace_enabled ? "on" : "off",
                    cfg.trace_dir.c_str(),
                    cfg.trace_quotes_csv ? "on" : "off",
                    cfg.trace_feed_window_ms);
        std::printf("  risk       : daily=%.2f pos_micro=%lld orders/h=%d "
                    "spacing=%ds open=%d spread=%.1f\n",
                    limits.max_daily_loss,
                    static_cast<long long>(limits.max_position_micro),
                    limits.max_orders_per_hour,
                    limits.min_order_spacing_sec,
                    limits.max_open_positions, limits.max_spread_points);
        for (const auto& [symbol, over] : limits.per_symbol) {
            std::printf("  risk sym   : %-8s pos_micro=%lld notional=%.2f\n",
                        symbol.c_str(),
                        static_cast<long long>(
                            over.max_position_micro.value_or(
                                limits.max_position_micro)),
                        over.max_notional.value_or(limits.max_notional));
        }
        std::printf("  ports      : metrics=%u extra_feed=%s extra_ea=%s "
                    "fanout=%s\n",
                    static_cast<unsigned>(cfg.metrics_port),
                    cfg.extra_feed_ports.c_str(), cfg.extra_ea_ports.c_str(),
                    cfg.fanout_ea_ports.c_str());
        std::printf("  next       : if fast/slow ports and symbols match the EAs, "
                    "start without --check-config\n");
        return cfg_loaded ? 0 : 2;
    }

    setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("config: %s%s (cwd %s)\n", cfg_path.c_str(),
                cfg_loaded ? "" : " [DEFAULTS]", cwd.c_str());
    std::printf(
        "hft_mvp | mode=%s symbols=%zu fast=%u slow=%u min_gap=%.1f lot=%.2f\n",
        cfg.mode.c_str(), symbol_names.size(),
        static_cast<unsigned>(cfg.fast_venue_id),
        static_cast<unsigned>(cfg.slow_venue_id), cfg.min_gap_points, cfg.lot);

    TickBuffer buffer;
    const std::int64_t point_px =
        static_cast<std::int64_t>(std::llround(cfg.point * 1e8));

    std::unique_ptr<TickWriter> tick_writer;
    if (cfg.persist_ticks) {
        tick_writer = std::make_unique<TickWriter>(cfg.ticks_dir, "", cfg.persist_encrypt,
                                                    cfg.ticks_key_path);
        if (tick_writer->ok())
            std::printf("tick log: %s\n", tick_writer->path().c_str());
        else
            std::printf("tick log: FAILED to open %s\n",
                        tick_writer->path().c_str());
    }
    MetricsSnap metrics_snap;
    metrics_snap.provider_total.store(
        static_cast<int>(provider_registry.size()),
        std::memory_order_relaxed);

    std::vector<std::unique_ptr<SymbolEngine>> engines;
    StrategyScheduler scheduler;
    hft::StrategyInstanceRegistry instance_registry;
    std::size_t slot_i = 0;
    std::map<std::uint32_t, double> global_venue_contracts;
    {
        std::string econ_error;
        if (!hft::parse_venue_contract_sizes(
                lookup_str(cfg.raw, "venue_contract_sizes", ""),
                &global_venue_contracts, &econ_error)) {
            std::printf("FATAL config: venue_contract_sizes: %s\n",
                        econ_error.c_str());
            return 2;
        }
    }
    for (std::size_t i = 0; i < symbol_names.size(); ++i) {
        const std::string& nm = symbol_names[i];
        const std::string engines_list =
            lookup_str(cfg.raw, nm + ".engines", cfg.strategy);
        std::map<std::uint32_t, double> venue_contracts =
            global_venue_contracts;
        {
            std::string econ_error;
            std::map<std::uint32_t, double> symbol_contracts;
            if (!hft::parse_venue_contract_sizes(
                    lookup_str(cfg.raw, nm + ".venue_contract_sizes", ""),
                    &symbol_contracts, &econ_error)) {
                std::printf("FATAL config: %s.venue_contract_sizes: %s\n",
                            nm.c_str(), econ_error.c_str());
                return 2;
            }
            for (const auto& [venue, contract] : symbol_contracts)
                venue_contracts[venue] = contract;
        }
        std::printf("DEBUG: symbol=%s engines_list='%s' default='%s' cfg.mode='%s'\n",
                    nm.c_str(), engines_list.c_str(), cfg.strategy.c_str(),
                    cfg.mode.c_str());
        std::uint8_t group_idx = 0;
        for (const auto& stype : split_list(engines_list)) {
            const std::string pf(nm + ".");
            // Per-symbol price increment: "<SYM>.point" overrides the global
            // cfg.point. Without this EURUSD/USDJPY would be scaled by XAUUSD's
            // 0.01 and every point-denominated number would be off by 10x-1000x.
            const double sym_point_d =
                lookup_num(cfg.raw, pf + "point", cfg.point);
            const Px sym_point_px = hft::resolve_symbol_point_px(sym_point_d);
            if (sym_point_px <= 0) {
                std::printf("FATAL config: %s.point must be > 0 and <= 1 "
                            "(got %g)\n", nm.c_str(), sym_point_d);
                return 2;
            }
            const int sym_digits = hft::point_px_digits(sym_point_px);
            std::int64_t gap_i = static_cast<std::int64_t>(std::llround(
                lookup_num(cfg.raw, pf + "min_gap_points", cfg.min_gap_points)));
            std::int64_t spread_i = static_cast<std::int64_t>(std::llround(
                lookup_num(cfg.raw, pf + "max_spread_points", limits.max_spread_points)));
            Lots lot_i = static_cast<Lots>(std::llround(
                lookup_num(cfg.raw, pf + "lot", cfg.lot) * LOT_SCALE));
            const Lots lot_cap = limits.for_symbol(nm).max_position_micro;
            if (lot_cap > 0 && lot_i > lot_cap) {
                std::printf("FATAL config: %s.lot (%lld micro) exceeds "
                            "risk max_position_per_symbol (%lld micro)\n",
                            nm.c_str(), static_cast<long long>(lot_i),
                            static_cast<long long>(lot_cap));
                return 2;
            }
            // Contract size per symbol for exact P&L (EURUSD 100000, crypto 1
            // unit per lot); `venue_contract_sizes` overrides it per broker.
            double contract_i =
                lookup_num(cfg.raw, pf + "contract_size", 100000.0);

            // Per-engine trade venue ("<SYM>.engine_venues": "2,3", index-
            // aligned with engines list; default = slow venue). Signals whose
            // venue_id differs are consumed and skipped — this is what makes
            // TwoLeg work: both engines run the same two-leg spread strategy,
            // each executes only on its own venue.
            const auto venue_list =
                split_list(lookup_str(cfg.raw, pf + "engine_venues", ""));
            const std::uint32_t venue_i =
                (group_idx < venue_list.size())
                    ? static_cast<std::uint32_t>(std::strtoul(
                          venue_list[group_idx].c_str(), nullptr, 10))
                    : cfg.slow_venue_id;
            if (!std::isfinite(contract_i) || contract_i <= 0.0 ||
                contract_i > 1.0e12) {
                std::printf("FATAL config: %s contract_size must be "
                            "> 0 and <= 1e12\n", nm.c_str());
                return 2;
            }
            contract_i = hft::venue_contract_size(
                venue_contracts, venue_i, contract_i);
            const std::string group_name(
                1, static_cast<char>('A' + group_idx));
            const std::string instance_name = nm + "/" + group_name;
            const LoadedPreset* preset_override = nullptr;
            if (const auto pit = loaded_preset_by_name.find(instance_name);
                pit != loaded_preset_by_name.end()) {
                const LoadedPreset& candidate = loaded_presets[pit->second];
                if (candidate.preset.strategy != stype ||
                    candidate.preset.symbol != nm) {
                    std::printf("WARN  preset %s: strategy/symbol changed in "
                                "config - config wins for endpoints\n",
                                candidate.path.c_str());
                } else if (candidate.preset.point_px != sym_point_px) {
                    std::printf("WARN  preset %s: point_px changed in config - "
                                "preset state only\n",
                                candidate.path.c_str());
                } else {
                    preset_override = &candidate;
                }
            }
            if (preset_override != nullptr &&
                !preset_override->preset.can_rebuild_live()) {
                std::printf("preset %s: pair strategy keeps config "
                            "parameters (state restored only)\n",
                            instance_name.c_str());
            }
            if (slot_i >= hft::kMaxMetricSymbols) {
                std::printf("FATAL config: more than %zu strategy tabs "
                                "(metrics slots)\n",
                                hft::kMaxMetricSymbols);
                return 2;
            }

            auto e = std::make_unique<SymbolEngine>(
                limits.for_symbol(nm), contract_i);
            e->symbol   = nm;
            e->group    = group_name;
            e->name     = instance_name;
            e->slot     = slot_i++;
            e->stg_type = stype;

            // Per-symbol one-leg TP/SL bracket ("<SYM>.tp_points"/".sl_points"),
            // defaulting to the global cfg.tp_points/cfg.sl_points. Resolved
            // here so each symbol in a mixed-asset config gets its own band.
            const double sym_tp_d =
                lookup_num(cfg.raw, pf + "tp_points", cfg.tp_points);
            const double sym_sl_d =
                lookup_num(cfg.raw, pf + "sl_points", cfg.sl_points);
            if (!std::isfinite(sym_tp_d) || sym_tp_d < 0.0 ||
                sym_tp_d > 1e6 || !std::isfinite(sym_sl_d) || sym_sl_d < 0.0 ||
                sym_sl_d > 1e6) {
                std::printf("FATAL config: %s tp_points/sl_points must be "
                            "finite and in 0..1000000\n", nm.c_str());
                return 2;
            }
            e->tp_points = static_cast<std::int64_t>(std::llround(sym_tp_d));
            e->sl_points = static_cast<std::int64_t>(std::llround(sym_sl_d));

            // E1: per-symbol A3/A4 exit knobs (fallback to global cfg.*).
            const double sym_cgap_d =
                lookup_num(cfg.raw, pf + "close_gap_points",
                           cfg.close_gap_points);
            const double sym_cgap_delay_d =
                lookup_num(cfg.raw, pf + "close_gap_start_delay_ms",
                           cfg.close_gap_start_delay_ms);
            const bool sym_use_cgap =
                lookup_num(cfg.raw, pf + "use_close_gap",
                           cfg.use_close_gap ? 1.0 : 0.0) != 0.0;
            const std::string sym_anchor = lookup_str(
                cfg.raw, pf + "tp_sl_anchor", cfg.tp_sl_anchor);
            if (!std::isfinite(sym_cgap_d) || sym_cgap_d < 0.0 ||
                sym_cgap_d > 1e6 || !std::isfinite(sym_cgap_delay_d) ||
                sym_cgap_delay_d < 0.0 || sym_cgap_delay_d > 600000.0) {
                std::printf("FATAL config: %s close_gap_points 0..1e6 and "
                            "close_gap_start_delay_ms 0..600000\n", nm.c_str());
                return 2;
            }
            {
                const double ou_theta_chk =
                    lookup_num(cfg.raw, pf + "ou_theta", 0.0);
                if (!std::isfinite(ou_theta_chk) || ou_theta_chk < 0.0 ||
                    ou_theta_chk > 1e6) {
                    std::printf("FATAL config: %s ou_theta must be 0..1e6 "
                                "(1/ms; 0 = off)\n", nm.c_str());
                    return 2;
                }
            }
            if (sym_anchor != "entry" && sym_anchor != "signal") {
                std::printf("FATAL config: %s.tp_sl_anchor must be entry or "
                            "signal\n", nm.c_str());
                return 2;
            }
            if (sym_anchor == "signal" && cfg.order_venue != "ea") {
                std::printf("FATAL config: %s.tp_sl_anchor=signal requires "
                            "order_venue=ea (position journal)\n", nm.c_str());
                return 2;
            }
            e->use_close_gap   = sym_use_cgap;
            e->close_gap_points = static_cast<std::int64_t>(
                std::llround(sym_cgap_d));
            e->close_gap_start_delay_ms = static_cast<std::int64_t>(
                std::llround(sym_cgap_delay_d));
            // OneLeg gap-based stop: cut when the fast-vs-slow gap widens by
            // this many points against the position (per symbol).
            //   > 0 : explicit gap stop
            //   = 0 : AUTO — when exit_mode=momentum this defaults to
            //         min_gap_points (prevents unbounded floating); other
            //         modes leave it off.
            //   < 0 : explicitly DISABLED (opt-out), even for momentum.
            e->exit_gap_widen_points = static_cast<std::int64_t>(std::llround(
                lookup_num(cfg.raw, pf + "exit_gap_widen_points", 0.0)));
            e->momentum_entry_points =
                lookup_num(cfg.raw, pf + "momentum_entry_points", 0.0);
            e->momentum_exit_points =
                lookup_num(cfg.raw, pf + "momentum_exit_points", 0.0);
            e->momentum_window_ms = static_cast<int>(std::llround(
                lookup_num(cfg.raw, pf + "momentum_window_ms", 1000.0)));
            // M4: if <SYM>.ou_theta is set (>0, 1/ms) and the operator did NOT
            // pin an explicit delay, derive the delay from one OU half-life so
            // the gap-convergence exit waits for the gap to half-close instead
            // of a hand-tuned constant. An explicit close_gap_start_delay_ms
            // always wins; theta=0 keeps current behaviour. Per symbol.
            {
                const double ou_theta = lookup_num(
                    cfg.raw, pf + "ou_theta", 0.0);
                const bool explicit_delay =
                    lookup_str(cfg.raw, pf + "close_gap_start_delay_ms", "\x01")
                        != "\x01";
                if (ou_theta > 0.0) {
                    const std::int64_t from_ou =
                        hft::ou_close_gap_delay_ms(ou_theta);
                    if (!explicit_delay && from_ou > 0) {
                        e->close_gap_start_delay_ms = from_ou;
                        std::printf("strategy [%s] ou_theta=%.6g -> "
                                    "close_gap_start_delay_ms=%lld\n",
                                    e->name.c_str(), ou_theta,
                                    static_cast<long long>(from_ou));
                    }
                    if (!e->use_close_gap)
                        std::printf("WARN %s.ou_theta set but use_close_gap is "
                                    "off; the derived delay has no effect\n",
                                    nm.c_str());
                }
            }
            e->tp_sl_anchor_signal = sym_anchor == "signal";
            // A4 safety, per symbol: a multi-slot TwoLeg close-gap would need a
            // per-slot ticket map; refuse it rather than close the wrong legs.
            if (e->use_close_gap && cfg.mode == "twoleg") {
                const int slots = static_cast<int>(std::llround(
                    lookup_num(cfg.raw, pf + "pair_slots", 1.0)));
                if (slots > 1) {
                    std::printf("FATAL config: %s.use_close_gap with "
                                "pair_slots>1 is not supported; set "
                                "pair_slots=1\n", nm.c_str());
                    return 2;
                }
            }


            // Only cross-venue strategies remain. Single-venue reversion
            // strategies (meanrev/rangefade/microrev/vwaprev/imbalance) do not
            // trade a price DIFFERENCE, so they are retired from dispatch; the
            // classes stay for unit/roadmap tests. ml_alpha is retired as an
            // entry (ML is a cross-venue GATE via <SYM>.ml_gate_model). hidden
            // is consolidated into momentum; leadlag aliases momentum.
            if (stype == "meanrev" || stype == "rangefade" ||
                stype == "microrev" || stype == "vwaprev" ||
                stype == "imbalance" || stype == "hidden") {
                std::printf("FATAL config: %s.engines='%s' is retired (does not "
                            "exploit a cross-venue price difference). Use "
                            "'momentum' (fast vs slow) or 'twoleg' (A vs B).\n",
                            nm.c_str(), stype.c_str());
                return 2;
            }
            if (stype == "leadlag") {
                // leadlag == momentum conceptually (fast vs slow mid gap).
                // Aliased by mapping to momentum in the dispatch below.
                std::printf("note: %s.engines='leadlag' -> momentum (alias)\n",
                            nm.c_str());
            }

            if (stype == "ml_alpha") {
                // Retired as an entry strategy: ML is a cross-venue GATE now.
                std::printf("FATAL config: %s.engines='ml_alpha' is retired as "
                            "an entry strategy. Use momentum/twoleg and attach "
                            "ML via %s.ml_gate_model.\n",
                            nm.c_str(), nm.c_str());
                return 2;
            } else if (stype == "hidden") {
                const auto& hp = hidden_plans[nm];
                e->strat = std::make_unique<OneLegHiddenStrategy>(
                    hp.fast_venue, hp.primary_venue, hp.hedge_venue,
                    hp.state, nm.c_str(), sym_point_px, gap_i, spread_i, lot_i);
                e->hidden_mode    = true;
                e->hidden_primary = venue_i == hp.primary_venue;
                e->hidden_hedge   = venue_i == hp.hedge_venue;
                e->exit_mode = "tpsl";
                std::printf(
                    "strategy [%s] oneleghidden fast=v%u primary=v%u "
                    "hedge=v%u trigger=%lld spread=%lld lot=%s trade=v%u "
                    "release=%.0fms\n",
                    e->name.c_str(), static_cast<unsigned>(hp.fast_venue),
                    static_cast<unsigned>(hp.primary_venue),
                    static_cast<unsigned>(hp.hedge_venue),
                    static_cast<long long>(gap_i),
                    static_cast<long long>(spread_i),
                    lots_to_string(lot_i).c_str(), venue_i,
                    static_cast<double>(hp.release_ns) / 1e6);
            } else if (stype == "twoleg") {
                // Cross-broker spread between MT5 leg A (venue 2) and leg B
                // (venue 3); the engine only executes the side matching its
                // trade_venue (set via engine_venues).
                const auto ml_it = multi_specs.find(nm);
                const PairSettings& pair_cfg = pair_settings[nm];
                if (ml_it != multi_specs.end()) {
                    e->strat = std::make_unique<MultiLegSpreadStrategy>(
                        ml_it->second, multi_books[nm], nm.c_str(), sym_point_px,
                        gap_i, spread_i, lot_i, multi_confirm_ns[nm]);
                    e->multi_leg = true;
                } else {
                    e->strat = std::make_unique<TwoLegSpreadStrategy>(
                        cfg.slow_venue_id, cfg.legb_venue_id, nm.c_str(),
                        sym_point_px, gap_i, spread_i, lot_i,
                        pair_cfg.confirm_ns, pair_cfg.slots,
                        pair_cfg.slot_wait_ns);
                    // S13 slots: engine-side mirror for the entry gate and
                    // DrawdownPerSlot book (points from the entry gap).
                    e->pair_slots      = pair_cfg.slots;
                    e->pair_slot_dd_x  = pair_cfg.slot_dd_points;
                    if (e->momentum_entry_points > 0.0 ||
                        e->momentum_exit_points > 0.0) {
                        if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                                e->strat.get()))
                            tl->set_momentum(e->momentum_entry_points,
                                             e->momentum_window_ms,
                                             e->momentum_exit_points);
                    }
                    // C: optional cross-venue ML gate. Opt-in per symbol via
                    // <SYM>.ml_gate_model (a layout="pair" model). Default off:
                    // missing key leaves the gate inactive.
                    {
                        const std::string gate_path = lookup_str(
                            cfg.raw, pf + "ml_gate_model", "");
                        if (!gate_path.empty()) {
                            OnnxStatus gonnx{};
                            e->ml_gate_model = load_model(gate_path, &gonnx);
                            if (!e->ml_gate_model.valid() ||
                                e->ml_gate_model.w.size() !=
                                    hft::kPairFeatureCount) {
                                std::printf(
                                    "WARN %s.ml_gate_model '%s' invalid or not "
                                    "a pair model (%zu weights, need %zu); gate "
                                    "OFF\n", nm.c_str(), gate_path.c_str(),
                                    e->ml_gate_model.w.size(),
                                    hft::kPairFeatureCount);
                                e->ml_gate_on = false;
                            } else {
                                e->ml_gate_on = true;
                                e->ml_scorer.reset(sym_point_px, 96);
                                e->ml_legb_venue = cfg.legb_venue_id;
                                std::printf("strategy [%s] twoleg ML gate ON "
                                            "model=%s\n", e->name.c_str(),
                                            gate_path.c_str());
                            }
                        }
                    }
                }
                e->exit_mode = lookup_str(cfg.raw, pf + "exit_mode",
                                          "combined_gap");
                // Opsi A: momentum gap-stop auto-on. If the operator left
                // exit_gap_widen_points unset (0) in momentum exit mode, use
                // min_gap_points as a sensible default gap stop so a widening
                // gap cannot float unbounded. A negative value is an explicit
                // opt-out (gap-stop disabled). Non-momentum modes keep 0 = off.
                if (e->exit_gap_widen_points == 0 &&
                    e->exit_mode == "momentum" && stype == "momentum") {
                    e->exit_gap_widen_points = gap_i > 0 ? gap_i : 0;
                    if (e->exit_gap_widen_points > 0)
                        std::printf(
                            "strategy [%s] momentum gap-stop AUTO = %lld pt "
                            "(set %sexit_gap_widen_points=-1 to disable)\n",
                            e->name.c_str(),
                            static_cast<long long>(e->exit_gap_widen_points),
                            pf.c_str());
                } else if (e->exit_gap_widen_points < 0) {
                    e->exit_gap_widen_points = 0; // explicit opt-out
                    std::printf(
                        "strategy [%s] momentum gap-stop DISABLED by opt-out\n",
                        e->name.c_str());
                }
                e->combined_target = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "combined_target_points", 30.0)));
                e->leg_tp = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "leg_tp_points", 3000.0)));
                e->leg_sl = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "leg_sl_points", 3000.0)));
                // S13 PairSpec basket money TP/SL, summed over BOTH legs in
                // broker account currency on the live mark. 0 = disabled.
                e->pair_tp_money = pair_cfg.tp_money;
                e->pair_sl_money = pair_cfg.sl_money;
                if (e->multi_leg) {
                    std::string legs;
                    for (const auto& s : ml_it->second) {
                        if (!legs.empty()) legs.push_back(',');
                        legs += std::to_string(s.venue_id);
                    }
                    std::printf("strategy [%s] multileg venues=%s gap=%lld "
                                "spread=%lld lot=%s trade=v%u exit=%s "
                                "target=%lld legTP=%lld legSL=%lld "
                                "confirm=%.0fms moneyTP=%.2f moneySL=%.2f\n",
                                e->name.c_str(), legs.c_str(),
                                static_cast<long long>(gap_i),
                                static_cast<long long>(spread_i),
                                lots_to_string(lot_i).c_str(), venue_i,
                                e->exit_mode.c_str(),
                                static_cast<long long>(e->combined_target),
                                static_cast<long long>(e->leg_tp),
                                static_cast<long long>(e->leg_sl),
                                static_cast<double>(pair_cfg.confirm_ns) /
                                    1e6,
                                pair_cfg.tp_money, pair_cfg.sl_money);
                } else {
                    std::printf("strategy [%s] twoleg v%u<->v%u gap=%lld spread=%lld lot=%s trade=v%u exit=%s target=%lld legTP=%lld legSL=%lld confirm=%.0fms moneyTP=%.2f moneySL=%.2f\n",
                                e->name.c_str(), cfg.slow_venue_id,
                                cfg.legb_venue_id, static_cast<long long>(gap_i),
                                static_cast<long long>(spread_i),
                                lots_to_string(lot_i).c_str(), venue_i,
                                e->exit_mode.c_str(),
                                static_cast<long long>(e->combined_target),
                                static_cast<long long>(e->leg_tp),
                                static_cast<long long>(e->leg_sl),
                                static_cast<double>(pair_cfg.confirm_ns) /
                                    1e6,
                                pair_cfg.tp_money, pair_cfg.sl_money);
                }
            } else if (stype == "meanrev") {
                const std::int64_t dev_i = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "entry_dev_points", 30)));
                const std::int64_t win_i = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "window", 20)));
                e->exit_dev = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "exit_dev_points", 5)));
                if (lookup_str(cfg.raw, pf + "exit_mode", "at_mean") == "at_mean")
                    e->exit_mode = "at_mean";
                e->strat = std::make_unique<MeanReversionStrategy>(
                    cfg.slow_venue_id, nm.c_str(), sym_point_px, dev_i, lot_i,
                    static_cast<std::size_t>(win_i > 0 ? win_i : 20));
                std::printf("strategy [%s] meanrev dev=%lld win=%lld lot=%s exit_dev=%lld\n",
                            e->name.c_str(), static_cast<long long>(dev_i),
                            static_cast<long long>(win_i),
                            lots_to_string(lot_i).c_str(),
                            static_cast<long long>(e->exit_dev));
            } else if (stype == "leadlag") {
                // leadlag consolidated into momentum (same fast-vs-slow gap
                // concept). Keep the config working by building momentum here.
                const int sig_mode = static_cast<int>(std::llround(lookup_num(
                    cfg.raw, pf + "signal_mode", cfg.signal_mode)));
                const double commission_pts = lookup_num(
                    cfg.raw, pf + "commission_points", cfg.commission_points);
                auto mo = std::make_unique<MomentumArbitrageStrategy>(
                    cfg.fast_venue_id, cfg.slow_venue_id, nm.c_str(),
                    sym_point_px, gap_i, spread_i, lot_i, sig_mode,
                    commission_pts);
                e->strat = std::move(mo);
                std::printf("strategy [%s] leadlag->momentum fast=v%u slow=v%u "
                            "gap=%lld\n", e->name.c_str(), cfg.fast_venue_id,
                            cfg.slow_venue_id, static_cast<long long>(gap_i));
            } else if (stype == "leadlag_persistence") {
                const int sig_mode = static_cast<int>(std::llround(lookup_num(
                    cfg.raw, pf + "signal_mode", 1.0)));
                const double commission_pts = lookup_num(
                    cfg.raw, pf + "commission_points", cfg.commission_points);
                const double slippage_pts = lookup_num(
                    cfg.raw, pf + "slippage_buffer_points", 5.0);
                const int persist_prints = static_cast<int>(std::llround(
                    lookup_num(cfg.raw, pf + "persist_prints", 3.0)));
                const int persist_window_ms = static_cast<int>(std::llround(
                    lookup_num(cfg.raw, pf + "persist_window_ms", 250.0)));
                const int quote_max_age_ms = static_cast<int>(std::llround(
                    lookup_num(cfg.raw, pf + "quote_max_age_ms", 250.0)));
                const double lead_decay_points = lookup_num(
                    cfg.raw, pf + "lead_decay_points", 10.0);
                if (sig_mode != 0 && sig_mode != 1) {
                    std::printf("FATAL config: %s.signal_mode must be 0 or 1\n",
                                nm.c_str());
                    return 2;
                }
                if (persist_prints < 1 || persist_prints > 20) {
                    std::printf("FATAL config: %s.persist_prints must be "
                                "1..20\n", nm.c_str());
                    return 2;
                }
                if (persist_window_ms < 50 || persist_window_ms > 5000) {
                    std::printf("FATAL config: %s.persist_window_ms must be "
                                "50..5000\n", nm.c_str());
                    return 2;
                }
                if (quote_max_age_ms < 10 || quote_max_age_ms > 5000) {
                    std::printf("FATAL config: %s.quote_max_age_ms must be "
                                "10..5000\n", nm.c_str());
                    return 2;
                }
                if (!std::isfinite(slippage_pts) || slippage_pts < 0.0 ||
                    slippage_pts > 10000.0) {
                    std::printf("FATAL config: %s.slippage_buffer_points must "
                                "be 0..10000\n", nm.c_str());
                    return 2;
                }
                if (!std::isfinite(lead_decay_points) ||
                    lead_decay_points < 0.0 || lead_decay_points > 100000.0) {
                    std::printf("FATAL config: %s.lead_decay_points must be "
                                "0..100000\n", nm.c_str());
                    return 2;
                }
                e->exit_mode = "tpsl";
                load_per_symbol_exit_knobs(*e, cfg, pf);
                const double close_after = lookup_num(
                    cfg.raw, pf + "close_after_sec", -1.0);
                if (close_after < 0.0)
                    e->close_after_sec =
                        cfg.close_after_sec > 0 ? cfg.close_after_sec : 60;
                e->strat = std::make_unique<LeadLagPersistenceStrategy>(
                    cfg.fast_venue_id, cfg.slow_venue_id, nm.c_str(),
                    sym_point_px, gap_i, spread_i, lot_i, persist_prints,
                    persist_window_ms, quote_max_age_ms, sig_mode,
                    commission_pts, slippage_pts, lead_decay_points);
                e->fresh_venues = {cfg.fast_venue_id, cfg.slow_venue_id};
                std::printf("strategy [%s] leadlag_persistence fast=v%u "
                            "slow=v%u gap=%lld spread=%lld prints=%d win=%dms "
                            "age=%dms decay=%.1f time_stop=%ds\n",
                            e->name.c_str(), cfg.fast_venue_id,
                            cfg.slow_venue_id, static_cast<long long>(gap_i),
                            static_cast<long long>(spread_i), persist_prints,
                            persist_window_ms, quote_max_age_ms,
                            lead_decay_points, e->close_after_sec);
            } else if (stype == "rangefade") {
                e->strat = std::make_unique<RangeFadeStrategy>(
                    cfg.slow_venue_id, nm.c_str(), sym_point_px,
                    static_cast<std::int64_t>(std::llround(
                        lookup_num(cfg.raw, pf + "band_points", gap_i * 2))),
                    spread_i, lot_i,
                    static_cast<std::size_t>(std::llround(
                        lookup_num(cfg.raw, pf + "window", 24))));
                std::printf("strategy [%s] rangefade band=%.1f win=%.0f\n",
                            e->name.c_str(),
                            lookup_num(cfg.raw, pf + "band_points", gap_i * 2),
                            lookup_num(cfg.raw, pf + "window", 24));
            } else if (stype == "microrev") {
                e->strat = std::make_unique<MicropriceReversionStrategy>(
                    cfg.slow_venue_id, nm.c_str(), sym_point_px,
                    static_cast<std::int64_t>(std::llround(
                        lookup_num(cfg.raw, pf + "min_div_points", gap_i))),
                    spread_i, lot_i);
                std::printf("strategy [%s] microrev min_div=%.1f\n",
                            e->name.c_str(),
                            lookup_num(cfg.raw, pf + "min_div_points", gap_i));
            } else if (stype == "vwaprev") {
                e->strat = std::make_unique<VwapReversionStrategy>(
                    cfg.slow_venue_id, nm.c_str(), sym_point_px,
                    static_cast<std::int64_t>(std::llround(
                        lookup_num(cfg.raw, pf + "band_points", gap_i * 2))),
                    spread_i, lot_i);
                std::printf("strategy [%s] vwaprev band=%.1f\n",
                            e->name.c_str(),
                            lookup_num(cfg.raw, pf + "band_points", gap_i * 2));
            } else if (stype == "imbalance") {
                e->strat = std::make_unique<ImbalanceScalperStrategy>(
                    cfg.slow_venue_id, nm.c_str(), sym_point_px,
                    lookup_num(cfg.raw, pf + "imbalance_threshold", 0.6),
                    spread_i, lot_i);
                std::printf("strategy [%s] imbalance thr=%.2f spread=%lld lot=%s\n",
                            e->name.c_str(),
                            lookup_num(cfg.raw, pf + "imbalance_threshold", 0.6),
                            static_cast<long long>(spread_i),
                            lots_to_string(lot_i).c_str());
            } else {
                // WP7 cost model: SignalMode and commission are per-symbol.
                const int sig_mode = static_cast<int>(std::llround(lookup_num(
                    cfg.raw, pf + "signal_mode", cfg.signal_mode)));
                const double commission_pts = lookup_num(
                    cfg.raw, pf + "commission_points", cfg.commission_points);
                // exit_mode for engine-loop OneLeg was never read from config,
                // so it stayed "tpsl". Honour <SYM>.exit_mode here so
                // momentum/at_mean/gap exits actually apply.
                e->exit_mode = lookup_str(cfg.raw, pf + "exit_mode", "tpsl");
                load_per_symbol_exit_knobs(*e, cfg, pf);
                // Opsi A: momentum gap-stop auto-on. If exit_gap_widen_points
                // is unset (0) and the exit is momentum, default it to the gap
                // threshold so a widening gap cannot float unbounded. A
                // negative value is an explicit opt-out.
                if (e->exit_gap_widen_points == 0 &&
                    e->exit_mode == "momentum") {
                    e->exit_gap_widen_points = gap_i > 0 ? gap_i : 0;
                    if (e->exit_gap_widen_points > 0)
                        std::printf(
                            "strategy [%s] momentum gap-stop AUTO = %lld pt "
                            "(set %sexit_gap_widen_points=-1 to disable)\n",
                            e->name.c_str(),
                            static_cast<long long>(e->exit_gap_widen_points),
                            pf.c_str());
                } else if (e->exit_gap_widen_points < 0) {
                    e->exit_gap_widen_points = 0;
                    std::printf(
                        "strategy [%s] momentum gap-stop DISABLED by opt-out\n",
                        e->name.c_str());
                }
                e->strat = std::make_unique<MomentumArbitrageStrategy>(
                    cfg.fast_venue_id, cfg.slow_venue_id, nm.c_str(), sym_point_px,
                    gap_i, spread_i, lot_i, sig_mode, commission_pts);
                if (auto* mo = dynamic_cast<MomentumArbitrageStrategy*>(
                        e->strat.get())) {
                    if (multi_fast_ids.size() > 1)
                        mo->set_fast_venues(multi_fast_ids);
                    if (!signal_ids.empty())
                        mo->set_signal_venues(signal_ids);
                    const auto git = gap_configs.find(nm);
                    if (git != gap_configs.end())
                        mo->configure_gap(git->second);
                    if (e->momentum_entry_points > 0.0 ||
                        e->momentum_exit_points > 0.0)
                        mo->set_momentum(e->momentum_entry_points,
                                         e->momentum_window_ms,
                                         e->momentum_exit_points);
                }
                std::printf("strategy [%s] momentum gap=%lld spread=%lld lot=%s "
                            "sig_mode=%d commission=%.2fpt point=%.8f(%ddp)\n",
                            e->name.c_str(), static_cast<long long>(gap_i),
                            static_cast<long long>(spread_i),
                            lots_to_string(lot_i).c_str(), sig_mode,
                            commission_pts, sym_point_d, sym_digits);
                if (multi_fast_ids.size() > 1)
                    std::printf("strategy [%s] reference providers=%zu "
                                "primary=%u signal=%zu\n",
                                e->name.c_str(), multi_fast_ids.size(),
                                cfg.fast_venue_id, signal_ids.size());
            }
            // #7: optionally score gaps on the depth microprice
            if (cfg.use_microprice) {
                if (auto* mo = dynamic_cast<MomentumArbitrageStrategy*>(
                        e->strat.get()))
                    mo->set_microprice(true);
                else if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                             e->strat.get()))
                    tl->set_microprice(true);
            }
            // Position-aware momentum (opt-in via config key).
            if (auto* mo2 = dynamic_cast<MomentumArbitrageStrategy*>(
                    e->strat.get())) {
                if (lookup_num(cfg.raw, pf + "momentum_position_aware",
                               lookup_num(cfg.raw, "momentum_position_aware",
                                          0.0)) != 0.0)
                    mo2->set_position_aware(true);
                e->refresh_position_aware_flag();
            }
            e->hedge_mirror =
                e->multi_leg || e->hidden_mode ||
                lookup_num(cfg.raw, pf + "hedge_mirror", 0.0) != 0.0;

            // Phase 0 protective guards (own-trades mode). Per-symbol keys
            // override the process-wide defaults in the config.
            ExecutionGuardConfig egc{};
            egc.enabled = lookup_num(cfg.raw, pf + "exec_guard_enabled",
                                     cfg.exec_guard_enabled ? 1.0 : 0.0) != 0.0;
            egc.threshold_ms = lookup_num(cfg.raw, pf + "exec_guard_threshold_ms",
                                          cfg.exec_guard_threshold_ms);
            egc.max_total = static_cast<int>(std::llround(lookup_num(
                cfg.raw, pf + "exec_guard_max_total", cfg.exec_guard_max_total)));
            egc.max_consecutive = static_cast<int>(std::llround(lookup_num(
                cfg.raw, pf + "exec_guard_max_consecutive",
                cfg.exec_guard_max_consecutive)));
            e->exec_guard.configure(egc);

            SlippageGuardConfig sgc{};
            sgc.enabled = lookup_num(cfg.raw, pf + "slip_guard_enabled",
                                     cfg.slip_guard_enabled ? 1.0 : 0.0) != 0.0;
            sgc.max_points = lookup_num(cfg.raw, pf + "slip_guard_points",
                                        cfg.slip_guard_points);
            sgc.max_total = static_cast<int>(std::llround(lookup_num(
                cfg.raw, pf + "slip_guard_max_total", cfg.slip_guard_max_total)));
            sgc.max_consecutive = static_cast<int>(std::llround(lookup_num(
                cfg.raw, pf + "slip_guard_max_consecutive",
                cfg.slip_guard_max_consecutive)));
            e->slip_guard.configure(sgc);

            e->hold_policy.min_hold_ms = static_cast<std::int64_t>(std::llround(
                lookup_num(cfg.raw, pf + "min_hold_sec", cfg.min_hold_sec) *
                1000.0));
            e->hold_policy.jitter_from_ms =
                static_cast<std::int64_t>(std::llround(lookup_num(
                    cfg.raw, pf + "random_close_from_sec",
                    cfg.random_close_from_sec) *
                1000.0));
            e->hold_policy.jitter_to_ms =
                static_cast<std::int64_t>(std::llround(lookup_num(
                    cfg.raw, pf + "random_close_to_sec",
                    cfg.random_close_to_sec) *
                1000.0));
            e->rng.seed(0xC0FFEEULL ^ static_cast<std::uint64_t>(e->slot));
            if (egc.enabled || sgc.enabled)
                std::printf("guard [%s] exec=%s %.0fms max %d/%d | "
                            "slip=%s %.1fpt max %d/%d\n",
                            e->name.c_str(), egc.enabled ? "on" : "off",
                            egc.threshold_ms, egc.max_total, egc.max_consecutive,
                            sgc.enabled ? "on" : "off", sgc.max_points,
                            sgc.max_total, sgc.max_consecutive);
            if (e->hold_policy.active())
                std::printf("hold [%s] min=%lldms jitter=[%lld..%lld]ms\n",
                            e->name.c_str(),
                            static_cast<long long>(e->hold_policy.min_hold_ms),
                            static_cast<long long>(e->hold_policy.jitter_from_ms),
                            static_cast<long long>(e->hold_policy.jitter_to_ms));

            // Venue assignment + per-engine freshness set (staleness gate
            // checks these venues instead of the global fast/slow pair).
            e->trade_venue = venue_i;
            // Broker wire name for this venue, so an order routed to an EA
            // terminal charts the symbol the terminal actually knows
            // (XAUUSD -> XAUUSDs). cFIX venues speak the canonical name.
            if (venue_i == cfg.slow_venue_id)
                e->wire_symbol = wire_a;
            else if (venue_i == cfg.legb_venue_id)
                e->wire_symbol = wire_b;
            e->point_px = sym_point_px;
            e->price_digits = sym_digits;
            e->keeper.set_point_px(sym_point_px);
            if (e->multi_leg && multi_specs.count(nm) != 0) {
                for (const auto& s : multi_specs[nm]) {
                    if (s.venue_id == e->trade_venue)
                        e->price_multiplier = s.price_multiplier;
                }
            }
            if (exec_policies.count(nm) != 0)
                e->exec_policy = exec_policies[nm];
            e->trade_provider = provider_registry.find(e->trade_venue);
            if (e->trade_provider == nullptr ||
                e->trade_provider->role() != ProviderRole::Slow ||
                !e->trade_provider->serves(nm)) {
                std::printf("FATAL providers: engine [%s] trade venue %u is "
                            "not a registered SLOW provider for %s\n",
                            e->name.c_str(),
                            static_cast<unsigned>(e->trade_venue),
                            nm.c_str());
                return 2;
            }
            if (stype == "momentum" || stype == "leadlag" ||
                stype == "leadlag_persistence") {
                e->fast_provider =
                    provider_registry.find(cfg.fast_venue_id);
                if (e->fast_provider == nullptr ||
                    e->fast_provider->role() != ProviderRole::Fast ||
                    !e->fast_provider->serves(nm)) {
                    std::printf("FATAL providers: %s engine [%s] ",
                                stype.c_str(), e->name.c_str());
                    std::printf("reference fast venue %u is not a registered "
                                "FAST provider for %s\n",
                                static_cast<unsigned>(cfg.fast_venue_id),
                                nm.c_str());
                    return 2;
                }
                for (const auto id : signal_ids) {
                    const Provider* signal =
                        provider_registry.find(id);
                    if (signal == nullptr ||
                        signal->role() != ProviderRole::Signal ||
                        !signal->serves(nm))
                        continue;
                    e->signal_providers.push_back(signal);
                }
            } else if (stype == "hidden") {
                e->fast_provider =
                    provider_registry.find(hidden_plans[nm].fast_venue);
            }
            if (stype == "hidden") {
                const auto& hp = hidden_plans[nm];
                e->fresh_venues = {hp.fast_venue, hp.primary_venue,
                                   hp.hedge_venue};
            } else if (stype == "twoleg") {
                if (e->multi_leg) {
                    for (const auto& s : multi_specs[nm])
                        e->fresh_venues.push_back(s.venue_id);
                } else {
                    e->fresh_venues = {cfg.slow_venue_id,
                                       cfg.legb_venue_id};
                }
            } else if (stype == "leadlag" ||
                       stype == "leadlag_persistence") {
                e->fresh_venues = {cfg.fast_venue_id,
                                   venue_i != 0 ? venue_i
                                                : cfg.slow_venue_id};
            } else if (stype == "momentum") {
                if (multi_fast_ids.size() > 1 || !signal_ids.empty()) {
                    e->fresh_venues = {venue_i != 0 ? venue_i
                                                    : cfg.slow_venue_id};
                    e->fresh_any_venues = multi_fast_ids;
                    for (const auto id : signal_ids) {
                        if (std::find(e->fresh_any_venues.begin(),
                                      e->fresh_any_venues.end(),
                                      id) == e->fresh_any_venues.end())
                            e->fresh_any_venues.push_back(id);
                    }
                } else {
                    e->fresh_venues = {cfg.fast_venue_id,
                                       venue_i != 0 ? venue_i
                                                    : cfg.slow_venue_id};
                }
            } else {
                e->fresh_venues = {venue_i != 0 ? venue_i : cfg.slow_venue_id};
            }

            // S3: register the tab and restore its persisted lifecycle. Numeric
            // parameters stay config-owned for base tabs; a matching preset is
            // only a state journal. Loading full parameters as a new tab is
            // handled by the preset roster below.
            hft::InstancePreset ip;
            ip.instance          = instance_name;
            ip.strategy          = stype;
            ip.symbol            = nm;
            ip.group             = group_name;
            ip.scheduler         = "global";
            ip.state             = "stopped";
            ip.fast_venue        = cfg.fast_venue_id;
            ip.slow_venue        = cfg.slow_venue_id;
            ip.legb_venue        = cfg.legb_venue_id;
            ip.trade_venue       = venue_i;
            ip.fast_venues       = multi_fast_ids;
            ip.signal_venues     = signal_ids;
            ip.point_px          = sym_point_px;
            ip.min_gap_points    = gap_i;
            ip.max_spread_points = spread_i;
            ip.lot               = lot_i;
            ip.exit_dev_points   = e->exit_dev;
            ip.exit_mode         = e->exit_mode;
            ip.combined_target_points = e->combined_target;
            ip.leg_tp_points     = e->leg_tp;
            ip.leg_sl_points     = e->leg_sl;
            ip.pair_tp_money     = e->pair_tp_money;
            ip.pair_sl_money     = e->pair_sl_money;
            ip.contract_size     = contract_i;
            ip.microprice        = cfg.use_microprice;
            ip.signal_mode       = static_cast<int>(std::llround(
                lookup_num(cfg.raw, pf + "signal_mode", cfg.signal_mode)));
            ip.commission_points = lookup_num(
                cfg.raw, pf + "commission_points", cfg.commission_points);
            if (stype == "ml_alpha") {
                ip.model_path = resolve_ml_model_path(cfg.raw, nm);
                ip.window = static_cast<std::size_t>(std::llround(
                    lookup_num(cfg.raw, pf + "window", 32)));
            } else if (stype == "meanrev") {
                ip.min_gap_points = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "entry_dev_points", 30.0)));
                ip.window = static_cast<std::size_t>(std::llround(
                    lookup_num(cfg.raw, pf + "window", 20)));
            } else if (stype == "rangefade") {
                ip.window = static_cast<std::size_t>(std::llround(
                    lookup_num(cfg.raw, pf + "window", 24)));
                ip.band_points = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "band_points", gap_i * 2)));
            } else if (stype == "vwaprev") {
                ip.band_points = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "band_points", gap_i * 2)));
            } else if (stype == "microrev") {
                ip.min_div_points = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "min_div_points", gap_i)));
            } else if (stype == "imbalance") {
                ip.imbalance_threshold = lookup_num(
                    cfg.raw, pf + "imbalance_threshold", 0.6);
            } else if (stype == "leadlag") {
                ip.confirm_ticks = static_cast<int>(std::llround(
                    lookup_num(cfg.raw, pf + "confirm_ticks", 3)));
            } else if (stype == "leadlag_persistence") {
                ip.persist_prints = static_cast<int>(std::llround(
                    lookup_num(cfg.raw, pf + "persist_prints", 3)));
                ip.persist_window_ms = static_cast<int>(std::llround(
                    lookup_num(cfg.raw, pf + "persist_window_ms", 250)));
                ip.quote_max_age_ms = static_cast<int>(std::llround(
                    lookup_num(cfg.raw, pf + "quote_max_age_ms", 250)));
                ip.slippage_buffer_points = lookup_num(
                    cfg.raw, pf + "slippage_buffer_points", 5.0);
                ip.lead_decay_points = lookup_num(
                    cfg.raw, pf + "lead_decay_points", 10.0);
            }
            if (ip.window == 0) ip.window = 1;
            const std::string desired_state =
                preset_override != nullptr ? preset_override->preset.state
                                           : std::string("running");
            if (instance_registry.size() >=
                static_cast<std::size_t>(cfg.max_instances)) {
                std::printf("FATAL config: max_instances=%d reached before "
                            "tab %s\n", cfg.max_instances,
                            instance_name.c_str());
                return 2;
            }
            std::string instance_error;
            hft::StrategyInstance* inst =
                instance_registry.add(std::move(ip), hft::now_ns(),
                                      &instance_error);
            if (inst == nullptr) {
                std::printf("FATAL instance %s: %s\n",
                            instance_name.c_str(), instance_error.c_str());
                return 2;
            }
            e->instance = inst;
            if (desired_state == "running") {
                inst->start(hft::now_ns());
            } else if (desired_state == "paused") {
                inst->start(hft::now_ns());
                inst->pause(hft::now_ns());
                e->paused = true;
                e->stopped = true;
            } else {
                e->stopped = true;
            }
            if (cfg.preset_autosave && !cfg.preset_dir.empty()) {
                const std::string preset_path = hft::instance_preset_path(
                    cfg.preset_dir, instance_name);
                inst->set_preset_path(preset_path);
                std::string save_error;
                if (!inst->preset().save_file(preset_path, &save_error)) {
                    std::printf("WARN  preset %s not saved: %s\n",
                                preset_path.c_str(), save_error.c_str());
                }
            }
            std::printf("instance [%s] %s %s v%u state=%s\n",
                        inst->name().c_str(), stype.c_str(), nm.c_str(),
                        static_cast<unsigned>(venue_i), desired_state.c_str());

            scheduler.add(nm, e->strat.get(), 0);
            metrics_snap.sym_active[e->slot].store(1, std::memory_order_relaxed);
            engines.push_back(std::move(e));
            ++group_idx;
        }
    }
    // S7: per-symbol Session Control state, configured before the hot loop.
    std::map<std::string, hft::SessionControl> session_controls;
    for (const auto& setup : session_setups) {
        hft::SessionControl control;
        control.configure(setup.cfg);
        if (control.enabled())
            std::printf("session [%s] initial=%.0fpt maxDD=%.1f%% "
                        "(new entries block until restart)\n",
                        setup.symbol.c_str(), setup.cfg.initial_balance_pt,
                        setup.cfg.max_drawdown_pct);
        session_controls.emplace(setup.symbol, std::move(control));
    }

    // Tick path: route_all hands back strategy pointers — map each strategy
    // to its owning engine (keying by NAME here broke A/B routing: names are
    // "EURUSD/A" while the lookup used symbol_name() == "EURUSD", so every
    // tick silently skipped the strategy).
    std::unordered_map<IStrategy*, SymbolEngine*> engine_by_strat;
    for (auto& e : engines) engine_by_strat[e->strat.get()] = e.get();

    // S22: a tab may link only to the built-in global gate or to a profile
    // declared in this config. Unknown links are dropped, never opened.
    const auto schedule_profile_declared =
        [&](const std::string& name) -> bool {
            if (name.empty() || name == "global") return true;
            for (const auto& profile : cfg.schedule_profiles)
                if (profile.name == name) return true;
            return false;
        };

    // S3: preset-only tabs are cloned processors. They are instantiated after
    // the config roster so a saved .preset can add a tab without editing the
    // repo config. Pair strategies are rejected by the builder: their book is
    // owned by the sibling engine built above. A restored tab always begins
    // stopped; the operator presses Start, matching the "changed settings ->
    // Stop/Start" guard.
    for (const auto& item : loaded_presets) {
        const hft::InstancePreset& pp = item.preset;
        if (instance_registry.find(pp.instance) != nullptr) continue;
        if (!schedule_profile_declared(pp.scheduler)) {
            std::puts(("WARN  preset " + pp.instance +
                       ": scheduler link '" + pp.scheduler +
                       "' is not declared; tab ignored").c_str());
            continue;
        }
        if (!pp.can_rebuild_live()) {
            std::puts(("WARN  preset " + pp.instance +
                       ": pair strategy cannot be cloned as a tab").c_str());
            continue;
        }
        if (instance_registry.size() >=
                static_cast<std::size_t>(cfg.max_instances) ||
            slot_i >= hft::kMaxMetricSymbols) {
            std::puts(("WARN  preset " + pp.instance +
                       ": instance cap " +
                       std::to_string(cfg.max_instances) + " reached").c_str());
            break;
        }
        std::string build_error;
        auto extra = build_preset_engine(pp, limits, cfg, provider_registry,
                                        symbol_names, slot_i, &build_error);
        if (extra == nullptr) {
            std::puts(("WARN  preset " + pp.instance + " ignored: " +
                       build_error).c_str());
            continue;
        }
        extra->stopped = true;
        extra->paused = false;
        hft::InstancePreset stored = pp;
        stored.state = "stopped";
        std::string add_error;
        hft::StrategyInstance* inst =
            instance_registry.add(std::move(stored), hft::now_ns(),
                                  &add_error);
        if (inst == nullptr) {
            std::puts(("WARN  preset " + pp.instance + " ignored: " +
                       add_error).c_str());
            continue;
        }
        inst->set_preset_path(item.path);
        extra->instance = inst;
        scheduler.add(extra->symbol, extra->strat.get(), 0);
        engine_by_strat[extra->strat.get()] = extra.get();
        metrics_snap.sym_active[extra->slot].store(1,
                                                   std::memory_order_relaxed);
        std::puts(("instance [" + std::string(inst->name()) + "] " +
                   pp.strategy + " " + pp.symbol + " v" +
                   std::to_string(pp.trade_venue) +
                   " state=stopped (preset)").c_str());
        engines.push_back(std::move(extra));
        ++slot_i;
    }


    std::unique_ptr<MetricsServer> metrics_server;
    if (cfg.metrics_port > 0) {
        std::vector<std::string> mnames;
        for (const auto& e : engines) mnames.push_back(e->name);
        metrics_server = std::make_unique<MetricsServer>(
            metrics_snap, "127.0.0.1", cfg.metrics_port, mnames.data(),
            mnames.size(),
            std::getenv("METRICS_TOKEN") ? std::getenv("METRICS_TOKEN") : "");
        std::printf("metrics : http://localhost:%u/metrics\n",
                    static_cast<unsigned>(cfg.metrics_port));
    }

    // Track the ML entry so the online learner updates from the REAL feature
    // vector of the position when it closes. Keyed by position_id (same id for
    // the entry fill and its closing fill), not order_id, so matching is exact
    // and multi-position safe.
    struct MlEntry { double score = 0.0; std::vector<double> features; };
    std::unordered_map<std::uint64_t, MlEntry> ml_entries; // position_id -> entry
    // M3 (Batch 3): signal-time snapshot keyed by client_order_id, captured when
    // the signal is dispatched and moved into ml_entries when the entry fill
    // reports the position_id. Removed on any terminal report for that order.
    std::unordered_map<std::uint64_t, MlEntry> ml_pending_signal;
    std::map<std::string, double> engine_pnl_history;      // engine name -> running PnL for promotion
    std::map<std::string, double> engine_win_rate;         // engine name -> win rate approximation

    // Online learning components (A/B promotion, checkpointing). Per-strategy
    // weight updates happen directly in MlAlphaStrategy::update_with_label (M0).
    AutoPromoter auto_promoter(100, 0.0);
    ModelCheckpoint checkpoint_mgr("./models", std::chrono::seconds(30));

    // Track ML engines for online learning and promotion
    std::vector<SymbolEngine*> ml_engines;
    for (auto& e : engines) {
        if (e->stg_type == "ml_alpha") {
            ml_engines.push_back(e.get());
            // Register engine metrics with auto-promoter
            // (metrics are stored in keeper for PnL tracking)
        }
    }

    std::vector<std::unique_ptr<IMarketDataSource>> sources;
    TcpSource* feeder_a = nullptr; // twoleg readiness gate (raw views)
    TcpSource* feeder_b = nullptr;
    std::unique_ptr<CTraderSpotSession>   ctrader_session;
    std::unique_ptr<FixMarketDataSession> cfix_quote_session;

    // S24: <fix_log_dir>/<session>-<host>.{messages,event}.current.log — file
    // names must not depend on venue characters, so sanitize to [A-Za-z0-9._-].
    const auto fix_log_prefix = [&](const char* session,
                                    const std::string& host) -> std::string {
        if (!cfg.fix_log_enabled) return {};
        std::string name = std::string(session) + "-" + host;
        for (char& c : name) {
            const bool ok =
                (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_';
            if (!ok) c = '_';
        }
        return cfg.fix_log_dir + "/" + name;
    };

    const auto add_hftfeed_fast = [&]() {
        FixSessionConfig sc;
        sc.host           = cfg.hftfeed_host;
        sc.port           = cfg.hftfeed_port;
        sc.ssl            = cfg.hftfeed_ssl;
        sc.tls_version    = cfg.hftfeed_tls;
        sc.log_prefix     = fix_log_prefix("hftfeed-fast", cfg.hftfeed_host);
        sc.sender_comp_id = cfg.hftfeed_sender_comp_id;
        sc.username       = cfg.hftfeed_username;
        sc.password = cfg.hftfeed_password; // Connections window (DPAPI)
        sc.gap_timeout_ms = cfg.fix_gap_timeout_ms;
        if (sc.password.empty()) {
            if (const char* pw = std::getenv("HFTFEED_PASSWORD")) sc.password = pw;
        }
        for (std::size_t i = 0; i < symbol_names.size(); ++i)
            sc.symbols.emplace_back(
                i < hftfeed_keys.size() ? hftfeed_keys[i] : hftfeed_keys.back(),
                symbol_names[i]);
        sources.push_back(std::make_unique<FixMarketDataSession>(sc, cfg.fast_venue_id));
    };

    const auto add_cfix_quote = [&](std::uint32_t venue_id) {
        FixSessionConfig sc;
        sc.host            = cfg.cfix_host;
        sc.port            = cfg.cfix_quote_port;
        sc.ssl             = cfg.cfix_quote_ssl;
        sc.tls_version     = cfg.cfix_quote_tls;
        sc.log_prefix      = fix_log_prefix("cfix-quote", cfg.cfix_host);
        sc.sender_comp_id  = cfg.cfix_sender_comp_id;
        sc.target_comp_id  = cfg.cfix_target_comp_id;
        sc.target_sub_id   = "QUOTE";
        sc.sender_sub_id   = cfg.cfix_sender_sub_id.empty()
                                 ? "QUOTE"
                                 : cfg.cfix_sender_sub_id;
        sc.username        = cfg.cfix_username;
        sc.md_update_type_incremental = true;
        sc.md_chunk_size              = cfg.cfix_chunk;
        sc.cfix_security_list         = cfg.cfix_security_list;
        sc.gap_timeout_ms             = cfg.fix_gap_timeout_ms;
        sc.password = cfg.cfix_password; // Connections window (DPAPI)
        if (sc.password.empty()) {
            if (const char* pw = std::getenv("CFIXAPI_PASSWORD")) sc.password = pw;
        }
        if (cfg.cfix_discover) {
            // symbol-id discovery: subscribe EVERY candidate id with a
            // provisional name "F<id>" — the tick log then reveals which id
            // quotes the instrument we are looking for (match by price range)
            for (const auto& key : cfix_ids)
                sc.symbols.emplace_back(key, "F" + key);
            std::printf("cfix DISCOVERY: %zu candidate ids subscribed\n",
                        sc.symbols.size());
        } else {
            for (std::size_t i = 0; i < symbol_names.size(); ++i)
                sc.symbols.emplace_back(
                    i < cfix_ids.size() ? cfix_ids[i] : cfix_ids.back(),
                    symbol_names[i]);
        }
        cfix_quote_session = std::make_unique<FixMarketDataSession>(sc, venue_id);
        sources.push_back(std::make_unique<SessionView>(cfix_quote_session.get()));
    };

    if (cfg.mode == "hftfeed") {
        add_hftfeed_fast();
        sources.push_back(make_wire_source(cfg.slow_tcp_port, cfg.slow_venue_id,
                                           wire_a));
        std::printf("hftfeed: %s:%u (fast, %zu symbols) + tcp :%u (slow, EA)\n",
                    cfg.hftfeed_host.c_str(), static_cast<unsigned>(cfg.hftfeed_port),
                    symbol_names.size(), static_cast<unsigned>(cfg.slow_tcp_port));
        std::printf("hftfeed: TRIAL POSTPONED (ditunda) — mode kept for later activation\n");
    } else if (cfg.mode == "cfix" || cfg.mode == "cfix-demo") {
        if (cfg.mode == "cfix") {
            add_cfix_quote(cfg.fast_venue_id);
            sources.push_back(make_wire_source(cfg.slow_tcp_port,
                                              cfg.slow_venue_id, wire_a));
            std::printf("cfix mode: %s:%u (fast) + tcp :%u (slow, EA)\n",
                        cfg.cfix_host.c_str(), static_cast<unsigned>(cfg.cfix_quote_port),
                        static_cast<unsigned>(cfg.slow_tcp_port));
        } else {
            sources.push_back(std::make_unique<ReplaySource>(cfg.fast_replay_path,
                                                             cfg.fast_venue_id));
            add_cfix_quote(cfg.slow_venue_id);
            std::printf("cfix-demo mode: replay (fast) + %s:%u (slow, cFIX quote)\n",
                        cfg.cfix_host.c_str(), static_cast<unsigned>(cfg.cfix_quote_port));
        }
    } else if (cfg.mode == "udp") {
        sources.push_back(std::make_unique<UdpSource>(cfg.fast_udp_port, cfg.fast_venue_id,
                                                 cfg.fast_udp_group));
        sources.push_back(std::make_unique<UdpSource>(cfg.slow_udp_port, cfg.slow_venue_id,
                                                 cfg.slow_udp_group));
        std::printf("listening: udp :%u (fast) :%u (slow)\n",
                    static_cast<unsigned>(cfg.fast_udp_port),
                    static_cast<unsigned>(cfg.slow_udp_port));
    } else if (cfg.mode == "dpdk") {
        // Linux DPDK fast leg (stub builds degrade to an empty source).
        // Extra EAL args (vdevs, PCI allow-list, --no-huge) via the
        // HFT_DPDK_EAL_ARGS environment variable — host-specific.
        sources.push_back(
            std::make_unique<DpdkSource>(cfg.dpdk_port, cfg.fast_venue_id,
                                             cfg.dpdk_eal_args));
        sources.push_back(make_wire_source(cfg.slow_tcp_port,
                                          cfg.slow_venue_id, wire_a));
        std::printf("dpdk mode: port %d (fast, zero-copy) + tcp :%u (slow, EA)\n",
                    cfg.dpdk_port, static_cast<unsigned>(cfg.slow_tcp_port));
    } else if (cfg.mode == "twoleg") {
        // Two EA broker legs: venue 2 = broker A feeder, venue 3 = broker B
        // feeder; executors (order_venue "ea") pair per venue below.
        auto raw_a = std::make_unique<TcpSource>(cfg.slow_tcp_port,
                                                 cfg.slow_venue_id);
        auto raw_b = std::make_unique<TcpSource>(cfg.legb_tcp_port,
                                                 cfg.legb_venue_id);
        feeder_a = raw_a.get();
        feeder_b = raw_b.get();
        sources.push_back(maybe_wire(std::move(raw_a), wire_a));
        sources.push_back(maybe_wire(std::move(raw_b), wire_b));
        std::printf("twoleg mode: EA feeder v%u :%u + v%u :%u\n",
                    cfg.slow_venue_id, static_cast<unsigned>(cfg.slow_tcp_port),
                    cfg.legb_venue_id, static_cast<unsigned>(cfg.legb_tcp_port));
    } else {
        sources.push_back(std::make_unique<ReplaySource>(cfg.fast_replay_path, cfg.fast_venue_id));
        sources.push_back(std::make_unique<ReplaySource>(cfg.slow_replay_path, cfg.slow_venue_id));
        std::printf("replay: %s + %s\n", cfg.fast_replay_path.c_str(),
                    cfg.slow_replay_path.c_str());
    }

    MarketFokGateway                 gateway;
    std::unique_ptr<FixOrderSession> fix_venue;
    std::unique_ptr<EaOrderVenue>    ea_venue;
    std::unique_ptr<EaOrderVenue>    ea_venue_b;
    std::unique_ptr<EaOrderVenue>    probe_venue;
    hft::ExecutionProbe              execution_probe;
    std::vector<std::unique_ptr<EaOrderVenue>> extra_eas;
    std::vector<std::unique_ptr<EaOrderVenue>> fanout_venues;
    std::unique_ptr<hft::AccountFanout> fanout;
    MultiVenueExecutor               multi;
    IOrderVenue*                     venue = &gateway;
    if (cfg.order_venue == "ctrader") {
        if (ctrader_session) {
            venue = ctrader_session.get();
        } else {
            std::printf("order venue: ctrader requested but no cTrader session "
                        "(mode is not ctrader/ctrader-demo) — staying on stub\n");
        }
    } else if (cfg.order_venue == "cfixapi") {
        FixOrderVenueConfig fc;
        fc.host              = cfg.cfix_host;
        fc.port              = cfg.cfix_trade_port;
        fc.ssl               = cfg.cfix_trade_ssl;
        fc.tls_version       = cfg.cfix_trade_tls;
        fc.log_prefix        = fix_log_prefix("cfix-trade", cfg.cfix_host);
        fc.sender_comp_id    = cfg.cfix_sender_comp_id;
        fc.sender_sub_id      = "TRADE";
        fc.target_comp_id     = cfg.cfix_target_comp_id;
        fc.target_sub_id      = "TRADE";
        fc.username           = cfg.cfix_username;
        fc.volume_in_units    = true;
        fc.omit_time_in_force = true;
        fc.omit_handl_inst    = true;
        fc.password = cfg.cfix_password; // Connections window (DPAPI)
        if (fc.password.empty()) {
            if (const char* pw = std::getenv("CFIXAPI_PASSWORD")) fc.password = pw;
        }
        for (std::size_t i = 0; i < symbol_names.size(); ++i)
            fc.symbols.emplace_back(symbol_names[i],
                                    i < cfix_ids.size() ? cfix_ids[i] : cfix_ids.back());
        fix_venue = std::make_unique<FixOrderSession>(fc);
        venue     = fix_venue.get();
    } else if (cfg.order_venue == "fix") {
        FixOrderVenueConfig fc;
        fc.host              = cfg.orderfix_host;
        fc.port              = cfg.orderfix_port;
        fc.ssl               = cfg.orderfix_ssl;
        fc.tls_version       = cfg.orderfix_tls;
        fc.log_prefix        = fix_log_prefix("orderfix", cfg.orderfix_host);
        fc.sender_comp_id    = cfg.orderfix_sender_comp_id;
        fc.username          = cfg.orderfix_username;
        fc.symbol            = symbol_names[0];
        if (const char* pw = std::getenv("FIXORDER_PASSWORD")) fc.password = pw;
        fix_venue = std::make_unique<FixOrderSession>(fc);
        venue     = fix_venue.get();
    } else if (cfg.order_venue == "ea") {
        // EA executors (connectors/mt5/MqlTradeExecutor.mq5 and
        // connectors/mt4/MqlTradeExecutor.mq4): each EA
        // connects to its listener and trades on ORDER|... commands.
        // Venue 2 = broker A (:ea_port), venue 3 = broker B (:ea_port_b,
        // created in twoleg mode). Per-venue id spaces avoid collisions.
        ea_venue = std::make_unique<EaOrderVenue>(cfg.ea_port,
                                                  symbol_names[0],
                                                  1000000,
                                                  std::getenv("EA_AUTH_TOKEN") ? std::getenv("EA_AUTH_TOKEN") : "");
        venue    = ea_venue.get();
        ea_venue->set_report_rate_limit(cfg.report_rate_limit_per_sec);
        ea_venue->set_recovery_venue(cfg.slow_venue_id);
        if (!wire_a.empty())
            ea_venue->set_audit_alias(canonical_symbol, wire_a);
        // Multi-symbol execution: the cFIX quote venue speaks bare names
        // (XAUUSD) while the MT terminal may use native names (XAUUSDs,
        // EURUSD.ecn). SPEC/ORDER/AUDIT must carry the native name. The
        // symbol_map convention is FROM=wire(native) TO=canonical (see
        // resolve_wire / SymbolRemapSource), so the EA alias is
        // (canonical=TO, wire=FROM). Without this a >1-symbol config aliases
        // nothing and the EA rejects every order with "symbol not found".
        {
            std::string smap = lookup_str(
                cfg.raw,
                "provider." + std::to_string(cfg.slow_venue_id) + ".symbol_map",
                "");
            if (smap.empty()) smap = lookup_str(cfg.raw, "symbol_map", "");
            for (const auto& kv : split_list(smap)) {
                const auto eq = kv.find('=');
                if (eq == std::string::npos || eq == 0 || eq + 1 >= kv.size())
                    continue;
                const std::string wire = kv.substr(0, eq);     // native name
                const std::string canon = kv.substr(eq + 1);   // strategy name
                // An explicit --wire-a (the symbol the UI/operator chose for
                // THIS terminal) wins over a stale symbol_map entry. Otherwise
                // a leftover "XAUUSDs=XAUUSD" from a different broker would
                // override the Exness "XAUUSD" and the EA rejects every order.
                if (canon == canonical_symbol && !wire_a.empty())
                    continue;
                ea_venue->set_audit_alias(canon, wire);
            }
        }
        multi.set_route(cfg.slow_venue_id, venue);
        std::printf("ea executor A: listening :%u (venue %u)\n",
                    static_cast<unsigned>(cfg.ea_port), cfg.slow_venue_id);
        if (cfg.mode == "twoleg") {
            ea_venue_b = std::make_unique<EaOrderVenue>(cfg.ea_port_b,
                                                        symbol_names[0],
                                                        2000000,
                                                        std::getenv("EA_AUTH_TOKEN") ? std::getenv("EA_AUTH_TOKEN") : "");
            multi.set_route(cfg.legb_venue_id, ea_venue_b.get());
            ea_venue_b->set_report_rate_limit(cfg.report_rate_limit_per_sec);
            ea_venue_b->set_recovery_venue(cfg.legb_venue_id);
            // The B terminal may trade a broker-native wire symbol while the
            // strategy uses the canonical one. AUDIT, SPEC and ORDER translate
            // per venue and answers normalize back to canonical. CLI --wire-b
            // wins for the canonical symbol; otherwise this venue's symbol_map
            // (P2.3: mirror venue A so A and B behave identically).
            if (!wire_b.empty())
                ea_venue_b->set_audit_alias(canonical_symbol, wire_b);
            {
                std::string smap = lookup_str(
                    cfg.raw, "provider." + std::to_string(cfg.legb_venue_id) +
                                 ".symbol_map",
                    "");
                if (smap.empty()) smap = lookup_str(cfg.raw, "symbol_map", "");
                for (const auto& kv : split_list(smap)) {
                    const auto eq = kv.find('=');
                    if (eq == std::string::npos || eq == 0 ||
                        eq + 1 >= kv.size())
                        continue;
                    const std::string wire = kv.substr(0, eq);
                    const std::string canon = kv.substr(eq + 1);
                    if (canon == canonical_symbol && !wire_b.empty())
                        continue; // explicit --wire-b wins
                    ea_venue_b->set_audit_alias(canon, wire);
                }
            }
            std::printf("ea executor B: listening :%u (venue %u)\n",
                        static_cast<unsigned>(cfg.ea_port_b),
                        cfg.legb_venue_id);
        }
    }
    if (cfg.order_venue == "ea") {
        // Extra EA venues (#15): ids 4,5,... aligned with extra feeds.
        const auto ex_ports = split_list(cfg.extra_ea_ports);
        for (std::size_t i = 0; i < ex_ports.size(); ++i) {
            const int port = std::atoi(ex_ports[i].c_str());
            if (port <= 0) continue;
            const auto vid = static_cast<std::uint32_t>(4 + i);
            extra_eas.push_back(std::make_unique<EaOrderVenue>(
                static_cast<std::uint16_t>(port),
                symbol_names[0],
                3000000 + static_cast<std::uint64_t>(i) * 1000000,
                std::getenv("EA_AUTH_TOKEN") ? std::getenv("EA_AUTH_TOKEN") : ""));
            multi.set_route(vid, extra_eas.back().get());
            extra_eas.back()->set_report_rate_limit(cfg.report_rate_limit_per_sec);
            extra_eas.back()->set_recovery_venue(vid);
            std::printf("ea EXT%zu: port %d venue %u\n", i + 1, port, vid);
        }
    }

    // S16: extra reference feeds (venue 4+i) are always started, even when
    // there is no EA executor for them: OneLegMulti uses them as FAST/SIGNAL
    // references only. Execution stays on slow_venue_id (EA A / FIX).
    for (std::size_t i = 0; i < extra_feed_list.size(); ++i) {
        const int fport = std::atoi(extra_feed_list[i].c_str());
        if (fport <= 0) continue;
        const auto vid = static_cast<std::uint32_t>(4 + i);
        sources.push_back(std::make_unique<TcpSource>(
            static_cast<std::uint16_t>(fport), vid));
        std::printf("feed EXT%zu: port %d venue %u (reference)\n",
                    i + 1, fport, vid);
    }

    std::printf("order venue: %s\n", cfg.order_venue.c_str());

    // MP-01 (audit Fase A): fail closed on LIVE + stub venue. The default
    // MarketFokGateway synthesises FILLED reports without sending a real order;
    // running it against a LIVE environment would book fake fills with no
    // broker activity. Detect "live" the same way the UI env is derived:
    // mode cfix/twoleg/hftfeed with a non-demo host. Demo/replay/udp may keep
    // the stub (offline pipeline).
    {
        const std::string& live_host = (cfg.mode == "hftfeed")
                                           ? cfg.hftfeed_host
                                           : cfg.cfix_host;
        bool live_env = false;
        if (cfg.mode == "cfix" || cfg.mode == "twoleg" ||
            cfg.mode == "hftfeed") {
            live_env = live_host.find("demo") == std::string::npos &&
                       live_host.find("Demo") == std::string::npos;
        }
        // MP-01 + MP-02: only real order venues may run LIVE. The default
        // venue is the synthetic MarketFokGateway (stub) used for ANY
        // unrecognised order_venue value (e.g. 'stub', 'fok', 'market_fok', a
        // typo): it books FILLED reports without sending an order. In LIVE we
        // allow only the real venues and fail closed otherwise, so an
        // unrecognised/typo'd value can never silently "fill" fake orders.
        const bool real_venue =
            (cfg.order_venue == "ea" || cfg.order_venue == "cfixapi" ||
             cfg.order_venue == "fix" || cfg.order_venue == "ctrader");
        if (live_env && !real_venue) {
            std::printf(
                "FATAL config: LIVE mode (host '%s') with order_venue='%s' "
                "uses the synthetic stub (no real orders). Use a real venue "
                "('ea', 'cfixapi', 'fix', 'ctrader') for live, or mode "
                "cfix-demo for offline.\n",
                (cfg.mode == "hftfeed" ? cfg.hftfeed_host : cfg.cfix_host)
                    .c_str(),
                cfg.order_venue.c_str());
            return 2;
        }
        // MP-03: the EA bridge authenticates inbound ORDER/REPORT with an AUTH
        // token from the EA_AUTH_TOKEN env var. An EMPTY token makes
        // EaOrderVenue accept any loopback client. The bind is 127.0.0.1, so the
        // exposure is host-local, but a live EA venue without a token is still
        // a real risk (any local process could drive orders). Fail closed on
        // live+ea+no-token unless the operator explicitly opts out.
        const bool ea_venue_used = (cfg.order_venue == "ea");
        const char* ea_tok = std::getenv("EA_AUTH_TOKEN");
        const bool tok_missing = (ea_tok == nullptr || ea_tok[0] == '\0');
        const char* opt_out = std::getenv("EA_ALLOW_NO_AUTH");
        const bool no_auth_ok = (opt_out != nullptr && opt_out[0] == '1');
        if (hft::ea_live_auth_missing(cfg.mode, live_host, cfg.order_venue,
                                      !tok_missing, no_auth_ok)) {
            std::printf(
                "FATAL config: LIVE EA venue with no EA_AUTH_TOKEN. The EA "
                "bridge would accept ANY local client's orders. Set the "
                "EA_AUTH_TOKEN env var (matching the EA), or set "
                "EA_ALLOW_NO_AUTH=1 to override for a trusted single-host "
                "setup.\n");
            return 2;
        }
        if (!tok_missing && ea_venue_used) {
            std::printf("EA auth: token present (length %zu)\n",
                        std::strlen(ea_tok));
        } else if (ea_venue_used) {
            std::printf("WARN  EA auth: no EA_AUTH_TOKEN (loopback-only bind; "
                        "any local client may connect)\n");
        }
    }

    // Wrap executors: orders dispatch by venue_id (TwoLeg broker A/B), report
    // drains round-robin all members. Single-venue setups see no difference.
    multi.set_fallback(venue);
    multi.add(venue);
    if (ea_venue_b) multi.add(ea_venue_b.get());
    for (auto& ev : extra_eas) multi.add(ev.get());
    venue = &multi;
    if (cfg.order_venue == "ea") {
        const auto fports = split_list(cfg.fanout_ea_ports);
        const auto fmults = split_list(cfg.fanout_multipliers);
        std::vector<hft::FanoutFollower> fw;
        for (std::size_t i = 0; i < fports.size(); ++i) {
            const int port = std::atoi(fports[i].c_str());
            if (port <= 0) continue;
            fanout_venues.push_back(std::make_unique<EaOrderVenue>(
                static_cast<std::uint16_t>(port),
                symbol_names[0],
                4000000 + static_cast<std::uint64_t>(i) * 1000000,
                std::getenv("EA_AUTH_TOKEN") ? std::getenv("EA_AUTH_TOKEN") : ""));
            fanout_venues.back()->set_report_rate_limit(cfg.report_rate_limit_per_sec);
            const double mult = i < fmults.size() ? std::atof(fmults[i].c_str()) : 1.0;
            fw.push_back({fanout_venues.back().get(), mult > 0 ? mult : 1.0});
            std::printf("fanout account EXT%zu: port %d x%.2f\n", i + 1, port,
                        mult > 0 ? mult : 1.0);
        }
        if (!fw.empty()) {
            fanout = std::make_unique<hft::AccountFanout>(venue, std::move(fw));
            venue = fanout.get();
        }
    }

    // S5: external-provider probe. A dedicated second EA is the canary, so a
    // test order never touches the strategy account or PositionKeeper book.
    if (cfg.exec_probe_enabled) {
        probe_venue = std::make_unique<EaOrderVenue>(
            cfg.exec_probe_port, exec_probe_symbol, 5000000,
            std::getenv("EA_AUTH_TOKEN") ? std::getenv("EA_AUTH_TOKEN") : "");
        probe_venue->set_report_rate_limit(0); // never queue probe reports
        hft::ExecutionProbeConfig pc{};
        pc.enabled = true;
        std::snprintf(pc.symbol, sizeof(pc.symbol), "%s",
                      exec_probe_symbol.c_str());
        pc.lots = static_cast<Lots>(std::llround(
            cfg.exec_probe_lot * static_cast<double>(LOT_SCALE)));
        pc.magic = cfg.exec_probe_magic;
        std::snprintf(pc.comment, sizeof(pc.comment), "%s", "HFT_PROBE");
        pc.threshold_ns = static_cast<Nanos>(std::llround(
            static_cast<double>(cfg.exec_probe_threshold_ms) * 1e6));
        pc.period_ns = static_cast<Nanos>(std::llround(
            cfg.exec_probe_period_sec * 1e9));
        pc.timeout_ns = static_cast<Nanos>(std::llround(
            cfg.exec_probe_timeout_ms * 1e6));
        std::string probe_error;
        if (!pc.validate(&probe_error)) {
            std::printf("FATAL config: exec_probe: %s\n",
                        probe_error.c_str());
            return 2;
        }
        execution_probe.configure(pc);
        std::printf(
            "exec probe: listening :%u %s lot=%s threshold=%dms "
            "period=%.0fs timeout=%.0fms (external test account EA)\n",
            static_cast<unsigned>(cfg.exec_probe_port),
            exec_probe_symbol.c_str(),
            lots_to_string(pc.lots).c_str(), cfg.exec_probe_threshold_ms,
            cfg.exec_probe_period_sec, cfg.exec_probe_timeout_ms);
    }

    // S12: ask every executor for its real contract spec, after the fan-out
    // wrapper exists so follower EAs receive the request too. EaOrderVenue
    // keeps it queued while the terminal is detached and re-sends on attach.
    for (const auto& e : engines)
        venue->request_symbol_spec(e->symbol.c_str());

    // S20: provider trace + Trades Discovery / Feed Speed Compare.
    std::unique_ptr<hft::TraceRecorder> trace;
    if (cfg.trace_enabled) {
        std::map<std::uint32_t, std::string> labels;
        labels[cfg.fast_venue_id] = cfg.fast_venue_name;
        labels[cfg.slow_venue_id] = cfg.slow_venue_name;
        if (cfg.mode == "twoleg")
            labels[cfg.legb_venue_id] = cfg.legb_venue_name;
        const auto extra_feeds = split_list(cfg.extra_feed_ports);
        for (std::size_t i = 0; i < extra_feeds.size(); ++i) {
            const auto vid = static_cast<std::uint32_t>(4 + i);
            labels.emplace(vid, "Feed" + std::to_string(4 + i));
        }
        trace = std::make_unique<hft::TraceRecorder>(
            cfg.trace_dir, labels, cfg.trace_quotes_csv,
            static_cast<Nanos>(cfg.trace_feed_window_ms * 1e6));
        if (trace->ok()) {
            std::string syms;
            for (const auto& s : symbol_names) {
                if (!syms.empty()) syms.push_back(',');
                syms += s;
            }
            trace->write_settings(
                "hft_mvp",
                {{"mode", cfg.mode},
                 {"symbols", syms},
                 {"order_venue", cfg.order_venue},
                 {"fast_venue_id", std::to_string(cfg.fast_venue_id)},
                 {"slow_venue_id", std::to_string(cfg.slow_venue_id)},
                 {"fast_venues", cfg.fast_venues},
                 {"signal_venues", cfg.signal_venues},
                 {"legb_venue_id", std::to_string(cfg.legb_venue_id)},
                 {"min_gap_points", std::to_string(cfg.min_gap_points)},
                 {"lot", std::to_string(cfg.lot)},
                 {"signal_mode", std::to_string(cfg.signal_mode)},
                 {"schedule_enabled", cfg.schedule.enabled ? "1" : "0"},
                 {"smart_close_enabled",
                  cfg.smart_close_enabled ? "1" : "0"},
                 {"volume_risk_pct",
                  std::to_string(cfg.volume_risk_pct)},
                 {"volume_equity_divider",
                  std::to_string(cfg.volume_equity_divider)},
                 {"ntrades", std::to_string(cfg.ntrades)}});
            std::printf("TRACE settings: %s/settings_%s.xml\n",
                        cfg.trace_dir.c_str(), trace->session().c_str());
        } else {
            trace.reset();
        }
    }
    // P0 crash recovery: journal + order watchdog
    const bool rec_active = (cfg.order_venue == "ea");
    hft::PositionJournal journal(rec_active ? "state/positions.journal" : "");
    hft::OrderJournal ojournal(rec_active ? cfg.journal_orders_path : "");
    hft::ComplianceLog clog(rec_active ? cfg.compliance_path : "");
    clog.prune_older_than(cfg.compliance_retention_days);
    const char* anchor_priv_env = std::getenv("HFT_ANCHOR_PRIVATE_KEY");
    hft::ComplianceAnchor anchor(
        rec_active ? cfg.compliance_anchor_path : std::string(),
        cfg.compliance_anchor_public_key,
        anchor_priv_env != nullptr ? std::string(anchor_priv_env) : std::string(),
        cfg.compliance_anchor_every > 0
            ? static_cast<std::size_t>(cfg.compliance_anchor_every)
            : std::size_t{1});
    if (anchor.enabled()) {
        if (!anchor.tail_ok())
            std::printf("ANCHOR  disabled: corrupt tail\n");
        else
            clog.set_anchor(&anchor, static_cast<std::size_t>(anchor.every()));
    }
    hft::Surveillance surv(hft::Surveillance::Config{});
    hft::ClockGuard clock_guard;
    bool clock_alert_logged = false;
    if (rec_active) { // chain marker: order ids restart per process
        hft::ComplianceEvent ss{};
        ss.ts_ns = now_ns();
        ss.kind = 3;
        ss.status = "SESSION_START";
        clog.append(ss);
    }
    hft::OrderReaper reaper;
    reaper.order_timeout_ns = 5000000000LL;
    reaper.probe_grace_ns   = 3000000000LL;
    const auto jstart = journal.open_tickets();
    bool rec_done = jstart.empty();
    bool rec_asked = false;
    bool rec_cancels_sent = false;
    // S7: periodic broker-book reconciliation state. Requests are serialised
    // (one in flight) and skipped while any order/close/pair is still moving.
    Nanos       last_order_activity_ns = 0;
    Nanos       recon_request_ns = 0;
    Nanos       recon_next_ns = 0;
    Nanos       recon_latch_until = 0;
    std::size_t recon_sym_index = 0;
    bool        recon_waiting = false;
    std::string recon_symbol;
    const std::vector<hft::PairRecord> pending_pairs = journal.open_pairs();
    std::vector<std::string> rec_syms;
    for (const auto& e : engines) {
        bool have = false;
        for (const auto& q : rec_syms) have = have || q == e->symbol;
        if (!have) rec_syms.push_back(e->symbol);
    }
    const bool recon_enabled =
        rec_active && fanout == nullptr && cfg.emergency_reconciler_sec > 0.0;
    if (recon_enabled) {
        const int warmup = cfg.startup_cooldown_sec > 5
                               ? cfg.startup_cooldown_sec
                               : 5;
        recon_next_ns = now_ns() +
            static_cast<Nanos>(warmup) * 1000000000LL;
    }

    // Startup readiness probe: twoleg needs BOTH feeder terminals attached
    // AND both EA executors connected before any entry may fire.
    const auto system_ready = [&]() -> bool {
        if (feeder_a != nullptr && !feeder_a->feeder_connected()) return false;
        if (feeder_b != nullptr && !feeder_b->feeder_connected()) return false;
        if (ea_venue != nullptr && !ea_venue->ea_connected()) return false;
        if (ea_venue_b != nullptr && !ea_venue_b->ea_connected()) return false;
        for (const auto& ev : extra_eas)
            if (!ev->ea_connected()) return false;
        for (const auto& fv : fanout_venues)
            if (!fv->ea_connected()) return false;
        // The S5 probe EA is an entry-risk canary, not the strategy executor.
        // It must not gate journal recovery/emergency AUDIT: an offline test
        // account may pause NEW entries, but exits and broker reconciles run.
        return true;
    };
    // S7 reads broker truth, not market data: this gate intentionally
    // ignores feeder freshness so a closed market or dead feed cannot hide a
    // stranded position.
    const auto executors_ready = [&]() -> bool {
        if (venue == nullptr) return false;
        if (ea_venue != nullptr && !ea_venue->ea_connected()) return false;
        if (ea_venue_b != nullptr && !ea_venue_b->ea_connected()) return false;
        for (const auto& ev : extra_eas)
            if (!ev->ea_connected()) return false;
        for (const auto& fv : fanout_venues)
            if (!fv->ea_connected()) return false;
        return true;
    };

    // Optional wire-symbol remap: brokers quote the same instrument under
    // different names ("BTCUSD" vs "BTCUSD.m") — canonicalize at the door so
    // both venues feed one strategy symbol. "symbol_map": "FROM=TO, ..."
    {
        std::vector<std::pair<std::string, std::string>> symbol_map;
        for (const auto& kv :
             split_list(lookup_str(cfg.raw, "symbol_map", ""))) {
            const auto eq = kv.find('=');
            if (eq != std::string::npos && eq > 0 && eq + 1 < kv.size())
                symbol_map.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
        if (!symbol_map.empty()) {
            for (auto& s : sources)
                s = std::make_unique<SymbolRemapSource>(std::move(s),
                                                        symbol_map);
            std::printf("symbol map: %zu rule(s) applied\n", symbol_map.size());
        }
    }

    std::atomic<bool> stop{false};
    std::thread feed([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            std::size_t n = 0;
            for (const auto& src : sources) n += src->poll(buffer);
            if (n > 0) continue;
            bool all_done = true;
            for (const auto& src : sources) all_done = all_done && src->done();
            if (all_done) break;
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        stop.store(true, std::memory_order_relaxed);
    });

    const auto    t_start           = std::chrono::steady_clock::now();
    std::uint64_t ticks_popped      = 0;
    // startup readiness: entries gated until feeders + executors are all
    // connected, then a short cooldown lets quotes settle
    Nanos  ready_since      = 0;
    bool   ready_announced  = false;
    bool   entries_paused   = false; // UI control (pause/resume)
    std::uint64_t orders_sent_local = 0;
    std::unordered_map<std::uint64_t, SymbolEngine*> order_owner_;
    std::unordered_map<std::uint64_t, bool> resting_orders; // limit/stop live
    std::unordered_map<std::uint64_t, Px>   order_ref;      // signal ref px per id
    std::unordered_map<std::uint64_t, double> order_edge;   // S10: signal edge pts per id
    std::unordered_map<std::uint64_t, Side> order_side;     // signal side per id
    std::unordered_map<std::uint64_t, bool> order_is_exit;  // true = close leg
    // Authoritative order-type label captured at send time (no report-time
    // fallback): buy-open / sell-open / buy-close / sell-close.
    std::unordered_map<std::uint64_t, const char*> order_type;
    std::map<std::pair<std::uint32_t, std::uint64_t>, ProtectState>
        protections; // S8: (executor venue, position ticket) -> bracket
    hft::DrawdownGuard dd_guard;
    std::unordered_map<std::string, hft::VolatilityFilter> vol_filters;
    std::vector<double> trade_returns;
    // #13 algo slicing state (TWAP/VWAP child orders)
    struct AlgoPending {
        std::vector<hft::AlgoSlice> slices;
        std::size_t next = 0;
        Nanos start_ns = 0;
        Nanos interval_ns = 0;
        Side side = Side::Buy;
        char symbol[12] = {};
        std::string engine;
        std::uint32_t venue = 0;
        Px ref = 0;
        double edge = 0.0; // S10: strategy edge at signal, points
        OrderType type = OrderType::Market;
        Px price = 0;
    };
    std::vector<AlgoPending> algo_queue;
    const auto cancel_algo_plans = [&](const char* why) {
        for (const auto& aq : algo_queue)
            ojournal.append_algo_done(aq.engine, why, now_ns());
        algo_queue.clear();
    };
    const hft::AlgoKind algo_kind = cfg.algo_execution == "vwap"
        ? hft::AlgoKind::Vwap : hft::AlgoKind::Twap;
    const bool algo_enabled = cfg.algo_execution == "twap" ||
                              cfg.algo_execution == "vwap";
    if (ojournal.enabled()) {
        for (const auto& p : ojournal.open_algo_plans())
            std::printf("RECOVERY algo plan cut by restart (NOT resumed): %s\n",
                        p.c_str());
    }
    std::unordered_map<std::uint32_t, hft::VenueQuote> venue_quotes;
    std::map<std::uint32_t, hft::VenueStats> venue_stats;
    hft::load_venue_stats(cfg.venue_stats_path, venue_stats);
    std::unordered_map<std::uint64_t, std::uint32_t> order_venue_of;
    struct CloseOrderRef {
        SymbolEngine* eng = nullptr;
        std::uint64_t ticket = 0;
        Px            entry_px = 0;
        Px            requested_px = 0;
        Side          entry_side = Side::Buy;
        Side          close_side = Side::Buy;
        Lots          qty = 0;
        Nanos         entry_ns = 0;
        Nanos         sent_ns = 0;
        double        entry_latency_ms = 0.0;
        std::int64_t  entry_slip_pts = 0;
        std::int64_t  exit_slip_target_pts = 0;
        std::int64_t  edge_pts = 0;
        double        gap_pts = 0.0;
        std::uint32_t venue = 0;
        char          reason[kUiTradeReasonLen] = {};
        char          symbol[kUiTradeSymbolLen] = {};
    };
    std::unordered_map<std::uint64_t, CloseOrderRef> close_orders;
    std::unordered_map<std::uint64_t, std::uint32_t> ticket_venue;
    std::vector<std::uint32_t> sor_ids;
    hft::SorConfig sor_cfg;
    sor_cfg.point_px = point_px;
    sor_cfg.latency_penalty_points = cfg.sor_latency_penalty_points;
    sor_cfg.health_penalty_points  = 100.0;
    sor_cfg.split_tolerance_points = static_cast<Px>(std::llround(cfg.sor_split_tolerance_points)) * point_px;
    sor_cfg.split_enabled = cfg.sor_split_tolerance_points > 0.0;
    hft::SmartOrderRouter sor_router(sor_cfg);
    if (cfg.sor_venues.empty()) {
        sor_ids.push_back(cfg.slow_venue_id);
        sor_ids.push_back(cfg.legb_venue_id);
        for (std::size_t i = 0; i < extra_eas.size(); ++i)
            sor_ids.push_back(static_cast<std::uint32_t>(4 + i));
    } else {
        for (const auto& s : split_list(cfg.sor_venues))
            sor_ids.push_back(static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10)));
    }
    std::unordered_map<std::uint32_t, Nanos> last_tick_ns;
    // Per-venue ticks/second meter for the desktop Datafeed panel (x10).
    struct VenueTps {
        Nanos         win_ns = 0;
        std::uint32_t n = 0;
        std::int32_t  x10 = 0;
        void on_tick(Nanos now) {
            if (win_ns == 0) win_ns = now;
            ++n;
            if (now - win_ns >= 1000000000LL) {
                x10 = static_cast<std::int32_t>(n * 10);
                n = 0;
                win_ns = now;
            }
        }
    };
    std::unordered_map<std::uint32_t, VenueTps> venue_tps;
    const Nanos   stale_limit_ns = static_cast<Nanos>(cfg.stale_limit_sec * 1e9);
    Nanos         lat_sum = 0;
    Nanos         lat_max = 0;
    std::uint64_t lat_n   = 0;
    bool          stale_warned = false;
    bool          route_miss_warned = false;

    // Hedge pairs in flight (parallel ORDER_INTENT dispatch)
    std::vector<HedgePair> hedge_pairs;

    // UI bridge: snapshot publisher (~100 ms seqlock write) + audit trail —
    // read-only consumers (hft_ui process); engine never blocks on the UI
    const char* ui_bridge_ns = std::getenv("HFT_UI_BRIDGE");
    hft::UiPublisher ui_publisher(ui_bridge_ns);
    // S3/S26: additive per-tab snapshot + commands. Never touches the frozen
    // v2/meta v1 layouts above; an old UI simply does not map it.
    hft::UiInstancePublisherV3 ui_instance_publisher(ui_bridge_ns);
    hft::UiMetaPublisher ui_meta_publisher(ui_bridge_ns); // optional diagnostics
    hft::UiSchedulePublisher ui_schedule_publisher(ui_bridge_ns);
    hft::UiSchedulePublisherV2 ui_schedule_v2_publisher(ui_bridge_ns);
    hft::UiScheduleEditReader ui_schedule_edit_reader(ui_bridge_ns);
    // UI-P1: confirmed-close journal for the Orders/Trades workspace.
    hft::UiTradePublisher ui_trade_publisher(ui_bridge_ns);
    // Strategy Trading: live Market Watch names per executor venue. Additive;
    // the UI falls back to the config symbol list when this mapping is absent.
    hft::UiSymbolsPublisher ui_symbols_publisher(ui_bridge_ns);
    hft::UiSymbolsBlob ui_symbols_blob{};
    // S22: mutable live copies. The config examples are the startup truth;
    // the Schedule workspace can override windows/holidays/links for this run.
    hft::ScheduleConfig live_global_schedule = cfg.schedule;
    live_global_schedule.close_all = cfg.schedule_close_all;
    std::vector<hft::ScheduleProfileConfig> live_schedule_profiles =
        cfg.schedule_profiles;
    const auto schedule_for_instance =
        [&](const hft::StrategyInstance* inst)
            -> const hft::ScheduleConfig* {
        if (inst == nullptr || inst->scheduler().empty() ||
            inst->scheduler() == "global")
            return &live_global_schedule;
        for (const auto& profile : live_schedule_profiles)
            if (profile.name == inst->scheduler())
                return &profile.schedule;
        return nullptr;
    };
    const auto schedule_link_of =
        [](const hft::StrategyInstance* inst) -> std::string {
        if (inst == nullptr) return "global";
        const std::string& link = inst->scheduler();
        return link.empty() ? std::string("global") : link;
    };
    Nanos last_ui_publish = 0;
    const Nanos t_start_ns = now_ns();

#ifdef _WIN32
    const std::uint32_t meta_pid = static_cast<std::uint32_t>(GetCurrentProcessId());
#else
    const std::uint32_t meta_pid = 0;
#endif
    // Meta is a single blob (frozen v1), so it carries one representative
    // point/digits. Use the first engine (the primary configured symbol) so
    // the display matches what the UI selects by default; per-feed values
    // still come from venue_quotes but share this scale (UI multi-digit is a
    // separate, additive v-next concern).
    Px meta_point_px = point_px;
    int meta_price_digits = 0;
    if (!engines.empty() && engines.front()->point_px > 0) {
        meta_point_px = engines.front()->point_px;
        meta_price_digits = engines.front()->price_digits;
    } else {
        double step = cfg.point;
        while (step < 0.999 && meta_price_digits < 8) {
            step *= 10.0;
            ++meta_price_digits;
        }
    }
    std::string meta_env = "CUSTOM";
    if (cfg.mode == "replay" || cfg.mode == "cfix-demo") {
        meta_env = "DEMO";
    } else if (cfg.mode.find("cfix") != std::string::npos) {
        meta_env = cfg.cfix_host.find("demo") != std::string::npos ? "DEMO"
                                                                 : "LIVE";
    } else if (cfg.mode == "hftfeed") {
        meta_env = cfg.hftfeed_host.find("demo") != std::string::npos ? "DEMO"
                                                                    : "LIVE";
    }
    const bool meta_cfix = cfg.mode == "cfix" || cfg.mode == "cfix-demo" ||
                           cfg.order_venue == "cfixapi";
    std::string meta_host = "local";
    std::string meta_account = "-";
    if (meta_cfix) {
        meta_host = cfg.cfix_host;
        meta_account = cfg.cfix_username;
    } else if (cfg.mode == "hftfeed") {
        meta_host = cfg.hftfeed_host;
        meta_account = cfg.hftfeed_username;
    } else if (cfg.mode == "replay") {
        meta_host = "fixtures";
    } else if (cfg.mode == "twoleg") {
        meta_host = "EA brokers A/B";
    } else if (cfg.mode == "udp" || cfg.mode == "dpdk") {
        meta_host = cfg.mode + " feed";
    }
    std::string meta_fast_src = cfg.fast_venue_name;
    std::string meta_slow_src =
        cfg.order_venue == "ea" ? "EA bridge" : cfg.slow_venue_name;
    if (cfg.mode == "cfix" || cfg.mode == "cfix-demo") {
        meta_fast_src = "cFIX quotes";
        meta_slow_src = cfg.order_venue == "ea" ? "EA bridge" : "cFIX trade";
    } else if (cfg.mode == "replay") {
        meta_fast_src = "replay fast";
        meta_slow_src = "replay slow";
    } else if (cfg.mode == "twoleg") {
        meta_fast_src = "EA broker A";
        meta_slow_src = "EA broker B";
    } else if (cfg.mode == "hftfeed") {
        meta_fast_src = "hftfeed FIX";
        meta_slow_src = "EA bridge";
    }
    const auto ui_publish = [&]() {
        const Nanos nowp = now_ns();
        if (nowp - last_ui_publish < 100000000LL) return;
        last_ui_publish = nowp;
        hft::UiSnapshot s{};
        s.ts_ns = static_cast<std::uint64_t>(nowp);
        s.uptime_ns = static_cast<std::uint64_t>(nowp - t_start_ns);
        s.ready = ready_since != 0 ? 1 : 0;
        const bool exec_probe_ok =
            !cfg.exec_probe_enabled ||
            (execution_probe.ready() && !execution_probe.blocked());
        const bool providers_ready = provider_registry.all_quoted();
        metrics_snap.provider_quoted.store(
            static_cast<int>(provider_registry.quoted_live_count()),
            std::memory_order_relaxed);
        metrics_snap.provider_ready.store(providers_ready ? 1 : 0,
                                          std::memory_order_relaxed);
        s.entries_enabled =
            (ready_since != 0 && exec_probe_ok && providers_ready &&
             nowp - ready_since >=
                 static_cast<Nanos>(cfg.startup_cooldown_sec) * 1000000000LL)
                ? 1 : 0;
        s.ticks_popped = metrics_snap.ticks_popped.load(std::memory_order_relaxed);
        s.ticks_pushed = metrics_snap.ticks_pushed.load(std::memory_order_relaxed);
        s.orders_sent = metrics_snap.orders_sent.load(std::memory_order_relaxed);
        s.fills = metrics_snap.fills.load(std::memory_order_relaxed);
        s.rejects = metrics_snap.rejects.load(std::memory_order_relaxed);
        s.risk_rejected = metrics_snap.risk_rejected.load(std::memory_order_relaxed);
        s.stale_gated = metrics_snap.stale_gated.load(std::memory_order_relaxed);
        s.unmatched = metrics_snap.unmatched.load(std::memory_order_relaxed);
        s.latency_sum_ns = metrics_snap.latency_sum_ns.load(std::memory_order_relaxed);
        s.latency_n = metrics_snap.latency_n.load(std::memory_order_relaxed);
        s.latency_max_ns = metrics_snap.latency_max_ns.load(std::memory_order_relaxed);
        s.ml_updates = metrics_snap.ml_online_updates_total.load(std::memory_order_relaxed);
        s.ml_promotions = metrics_snap.ml_auto_promotions_total.load(std::memory_order_relaxed);
        s.ml_checkpoints = metrics_snap.ml_checkpoint_saves_total.load(std::memory_order_relaxed);
        for (std::size_t i = 0;
             i < hft::kUiSymSlots && i < symbol_names.size(); ++i) {
            auto& d = s.sym[i];
            std::snprintf(d.name, sizeof(d.name), "%s", symbol_names[i].c_str());
            d.net_lots = metrics_snap.sym_net_lots[i].load(std::memory_order_relaxed);
            d.orders = metrics_snap.sym_orders[i].load(std::memory_order_relaxed);
            d.fills = metrics_snap.sym_fills[i].load(std::memory_order_relaxed);
            d.rejects = metrics_snap.sym_rejects[i].load(std::memory_order_relaxed);
            d.closes = metrics_snap.sym_closes[i].load(std::memory_order_relaxed);
            d.realized_cents = metrics_snap.sym_realized_cents[i].load(
                std::memory_order_relaxed);
            d.active = metrics_snap.sym_active[i].load(std::memory_order_relaxed);
        }
        // processor block: prefer an engine with open positions or an armed
        // pair; when everything is flat, publish the first engine anyway so
        // the processor card shows the LIVE gap (that is the point of the
        // processor view — see the setup before it fires)
        const SymbolEngine* picked = nullptr;
        for (const auto& e : engines) {
            if (!e->open_pos.empty() || e->pair_armed) {
                picked = e.get();
                break;
            }
        }
        if (picked == nullptr && !engines.empty()) picked = engines.front().get();
        s.proc_kind = static_cast<std::int32_t>(hft::UiProcKind::None);
        s.proc_stopped = 0;
        s.proc_armed = 0;
        s.proc_open_tickets = 0;
        if (picked != nullptr && picked->strat != nullptr) {
            const auto& e = *picked;
            std::snprintf(s.proc_name, sizeof(s.proc_name), "%s", e.name.c_str());
            std::snprintf(s.proc_symbol, sizeof(s.proc_symbol), "%s",
                          e.symbol.c_str());
            s.proc_stopped = e.stopped ? 1 : 0;
            s.proc_open_tickets = static_cast<std::int32_t>(e.open_pos.size());
            if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(e.strat.get())) {
                s.proc_kind = static_cast<std::int32_t>(hft::UiProcKind::TwoLegHedge);
                s.proc_armed = e.pair_armed ? 1 : 0;
                s.two_leg.a_bid = static_cast<float>(tl->last_a_bid()) / 1e8f;
                s.two_leg.a_ask = static_cast<float>(tl->last_a_ask()) / 1e8f;
                s.two_leg.b_bid = static_cast<float>(tl->last_b_bid()) / 1e8f;
                s.two_leg.b_ask = static_cast<float>(tl->last_b_ask()) / 1e8f;
                s.two_leg.entry_gap_pts = static_cast<float>(tl->pair_entry_gap_pts());
                s.two_leg.combined_pts = static_cast<float>(tl->dev_metric());
                s.two_leg.combined_target = static_cast<float>(e.combined_target);
                s.two_leg.leg_tp = static_cast<float>(e.leg_tp);
                s.two_leg.leg_sl = static_cast<float>(e.leg_sl);
                s.two_leg.stack = static_cast<std::int32_t>(e.open_pos.size());
                s.two_leg.stack_max = limits.max_open_positions;
            } else if (auto* mo = dynamic_cast<MomentumArbitrageStrategy*>(
                                e.strat.get())) {
                s.proc_kind = static_cast<std::int32_t>(hft::UiProcKind::OneLeg);
                s.one_leg.fast_px = static_cast<float>(mo->last_fast_bid()) / 1e8f;
                s.one_leg.slow_px = static_cast<float>(mo->last_slow_bid()) / 1e8f;
                s.one_leg.gap_pts = static_cast<float>(mo->last_gap_points());
                s.one_leg.min_gap_pts = static_cast<float>(mo->min_gap_points());
            } else if (auto* ml = dynamic_cast<MlAlphaStrategy*>(e.strat.get())) {
                s.proc_kind = static_cast<std::int32_t>(hft::UiProcKind::MLAlpha);
                const MlModel mm = ml->model();
                s.ml.w0 = static_cast<float>(mm.w.size() > 0 ? mm.w[0] : 0);
                s.ml.w1 = static_cast<float>(mm.w.size() > 1 ? mm.w[1] : 0);
                s.ml.w2 = static_cast<float>(mm.w.size() > 2 ? mm.w[2] : 0);
                s.ml.w3 = static_cast<float>(mm.w.size() > 3 ? mm.w[3] : 0);
                s.ml.b = static_cast<float>(mm.b);
                s.ml.threshold = static_cast<float>(mm.threshold);
                s.ml.last_score = static_cast<float>(ml->last_score());
            }
        }
        // S3: publish an internally consistent P&L + signal snapshot for
        // every tab. The registry owns identity/lifecycle; the engine book
        // owns the exact integers.
        for (auto& eo : engines) {
            if (eo->instance == nullptr) continue;
            Px mark = eo->last_trade_px;
            if (mark <= 0 && eo->keeper.open())
                mark = eo->keeper.avg_entry();
            hft::InstanceStats st{};
            st.signals = eo->signals;
            st.orders = eo->orders_sent;
            st.fills = eo->keeper.fills();
            st.closes = eo->closes;
            st.realized_points = eo->keeper.realized_points();
            st.realized_currency = eo->keeper.realized_pnl();
            const hft::ScheduleConfig* linked =
                schedule_for_instance(eo->instance);
            if (linked != nullptr) {
                st.schedule_state = static_cast<std::int32_t>(
                    hft::schedule_state_at(*linked, nowp));
                st.schedule_next_ns =
                    hft::schedule_next_change_ns(*linked, nowp);
            } else {
                st.schedule_state = static_cast<std::int32_t>(
                    hft::ScheduleState::Invalid);
                st.schedule_next_ns = 0;
            }
            if (mark > 0) {
                st.floating_points = eo->keeper.unrealized_points(mark);
                st.floating_currency = eo->keeper.unrealized_pnl(mark);
                st.mark_px = static_cast<double>(mark) / 100000000.0;
            }
            eo->instance->set_stats(st);
        }

        {
            // S26: additive per-tab snapshot. v2/meta v1 layouts untouched.
            hft::UiInstanceBlobV3 rows{};
            rows.ts_ns = static_cast<std::uint64_t>(nowp);
            rows.ready = s.ready;
            rows.entries_enabled = s.entries_enabled;
            rows.entries_paused = entries_paused ? 1 : 0;
            rows.provider_ready = providers_ready ? 1 : 0;
            bool any_schedule = live_global_schedule.enabled;
            for (const auto& profile : live_schedule_profiles)
                any_schedule = any_schedule || profile.schedule.enabled;
            rows.schedule_enabled = any_schedule ? 1 : 0;
            rows.max_instances = cfg.max_instances;
            double session_ccy = 0.0;
            double session_pts = 0.0;
            const auto& items = instance_registry.entries();
            const std::size_t count =
                items.size() < hft::kUiV3MaxInstances
                    ? items.size()
                    : hft::kUiV3MaxInstances;
            for (std::size_t i = 0; i < count; ++i) {
                const hft::StrategyInstance& inst = *items[i];
                const hft::InstancePreset& pr = inst.preset();
                const hft::InstanceStats& st = inst.stats();
                hft::UiInstanceV3& row = rows.instances[i];
                std::snprintf(row.name, sizeof(row.name), "%s",
                              pr.instance.c_str());
                std::snprintf(row.symbol, sizeof(row.symbol), "%s",
                              pr.symbol.c_str());
                std::snprintf(row.strategy, sizeof(row.strategy), "%s",
                              pr.strategy.c_str());
                std::snprintf(row.scheduler, sizeof(row.scheduler), "%s",
                              inst.scheduler().c_str());
                std::snprintf(row.preset, sizeof(row.preset), "%s",
                              inst.preset_path().c_str());
                row.state = static_cast<std::int32_t>(inst.state());
                row.state_since_ns = inst.state_since_ns();
                row.paired = pr.can_rebuild_live() ? 0 : 1;
                row.trade_venue = pr.trade_venue;
                row.schedule_state = st.schedule_state;
                row.schedule_next_ns = st.schedule_next_ns;
                row.signals = st.signals;
                row.orders = st.orders;
                row.fills = st.fills;
                row.closes = st.closes;
                row.realized_points = st.realized_points;
                row.floating_points = st.floating_points;
                row.realized_currency = st.realized_currency;
                row.floating_currency = st.floating_currency;
                row.mark_px = st.mark_px;
                session_ccy += st.pnl_currency();
                session_pts += st.pnl_points();
            }
            rows.instance_count = static_cast<std::int32_t>(count);
            rows.session_profit_currency = session_ccy;
            rows.session_profit_points = session_pts;
            // Estimate from the configured sizing baseline; the broker is
            // still the account-equity source of truth.
            rows.account_equity = cfg.account_equity + session_ccy;
            ui_instance_publisher.publish(rows);
        }

        ui_publisher.publish(s);
        // Phase UI-P0: optional diagnostics mapping for the new desktop UI.
        // Old engines simply do not create it; old UIs ignore it.
        if (!ui_meta_publisher.valid()) return;
        hft::UiMetaBlob meta{};
        meta.ts_ns = static_cast<std::uint64_t>(nowp);
        meta.pid = meta_pid;
        meta.ready = s.ready;
        meta.entries_enabled = s.entries_enabled;
        meta.entries_paused = entries_paused ? 1 : 0;
        meta.clock_offset_ms = static_cast<std::int32_t>(
            std::llround(clock_guard.median_offset_ms()));
        meta.clock_breached =
            (cfg.max_clock_offset_ms > 0.0 &&
             clock_guard.breached(cfg.max_clock_offset_ms)) ? 1 : 0;
        meta.stale_ms = static_cast<std::int32_t>(
            std::llround(cfg.stale_limit_sec * 1000.0));
        meta.point_px = meta_point_px;
        std::snprintf(meta.build, sizeof(meta.build), "%s %s", __DATE__, __TIME__);
        std::snprintf(meta.mode, sizeof(meta.mode), "%s", cfg.mode.c_str());
        std::snprintf(meta.env, sizeof(meta.env), "%s", meta_env.c_str());
        std::snprintf(meta.account, sizeof(meta.account), "%s",
                      meta_account.c_str());
        std::snprintf(meta.host, sizeof(meta.host), "%s", meta_host.c_str());

        const auto fill_feed = [&](hft::UiFeedMeta& f, std::uint32_t vid,
                                   const char* src, std::int32_t role) {
            std::snprintf(f.source, sizeof(f.source), "%s", src);
            f.role = role;
            f.price_digits = meta_price_digits;
            const auto qit = venue_quotes.find(vid);
            if (qit != venue_quotes.end()) {
                f.connected = 1;
                f.bid_px = qit->second.bid;
                f.ask_px = qit->second.ask;
                if (meta_point_px > 0 && f.ask_px > 0 && f.bid_px > 0)
                    f.spread_pts = static_cast<std::int32_t>(
                        (f.ask_px - f.bid_px) / meta_point_px);
                f.subscribed = qit->second.fresh ? 1 : 0;
            }
            const auto tit = last_tick_ns.find(vid);
            if (tit != last_tick_ns.end())
                f.last_tick_ns = static_cast<std::int64_t>(tit->second);
            const auto xit = venue_tps.find(vid);
            if (xit != venue_tps.end()) f.tps_x10 = xit->second.x10;
        };

        for (std::size_t i = 0;
             i < engines.size() && i < hft::kUiMetaMaxEngines; ++i) {
            const auto& e = *engines[i];
            auto& d = meta.engines[meta.engine_count];
            std::snprintf(d.name, sizeof(d.name), "%s", e.name.c_str());
            std::snprintf(d.symbol, sizeof(d.symbol), "%s", e.symbol.c_str());
            std::snprintf(d.strategy, sizeof(d.strategy), "%s",
                          e.stg_type.c_str());
            if (dynamic_cast<const TwoLegSpreadStrategy*>(e.strat.get()) != nullptr ||
                dynamic_cast<const MultiLegSpreadStrategy*>(e.strat.get()) != nullptr ||
                dynamic_cast<const OneLegHiddenStrategy*>(e.strat.get()) != nullptr)
                d.kind = 2;
            else if (dynamic_cast<const MomentumArbitrageStrategy*>(
                         e.strat.get()) != nullptr)
                d.kind = 1;
            else if (dynamic_cast<const MlAlphaStrategy*>(e.strat.get()) != nullptr)
                d.kind = 3;
            else
                d.kind = 4;
            d.stopped = e.stopped ? 1 : 0;
            d.entries_paused = entries_paused ? 1 : 0;
            d.open_positions = static_cast<std::int32_t>(e.open_pos.size());
            d.exec_blocked = e.exec_guard.blocked() ? 1 : 0;
            d.slip_blocked = e.slip_guard.blocked() ? 1 : 0;
            d.exec_total = e.exec_guard.total_above();
            d.exec_consec = e.exec_guard.consecutive_above();
            d.slip_total = e.slip_guard.total_above();
            d.slip_consec = e.slip_guard.consecutive_above();
            d.net_lots = static_cast<std::int64_t>(e.keeper.net_lots());
            d.realized_cents = static_cast<std::int64_t>(
                std::llround(e.keeper.realized_pnl() * 100.0));
            d.orders = e.orders_sent;
            d.fills = e.keeper.fills();
            d.closes = e.closes;
            d.signals = e.signals;
            d.gap_x100 = static_cast<std::int32_t>(std::llround(
                e.strat != nullptr ? e.strat->dev_metric() * 100.0 : 0.0));
            d.spacing_remain_ms = static_cast<std::int32_t>(
                e.risk.spacing_remaining_ns(nowp) / 1000000LL);
            if (d.kind == 2) {
                fill_feed(d.fast, cfg.slow_venue_id, "EA broker A",
                          hft::UiFeed_Fast);
                fill_feed(d.slow, cfg.legb_venue_id, "EA broker B",
                          hft::UiFeed_Slow);
            } else {
                fill_feed(d.fast, cfg.fast_venue_id, meta_fast_src.c_str(),
                          hft::UiFeed_Fast);
                fill_feed(d.slow, cfg.slow_venue_id, meta_slow_src.c_str(),
                          hft::UiFeed_Slow);
            }
            ++meta.engine_count;
        }
        ui_meta_publisher.publish(meta);
    };
    const auto ui_audit = [&](std::uint32_t kind, const std::string& eng_name,
                              const std::string& text) {
        ui_publisher.push_audit(kind, eng_name.c_str(), text.c_str());
    };

    // Risk and guard gates run on every signal. Put the reason in the operator
    // audit log without flooding its finite ring: one row when the gate starts
    // rejecting and at most one reminder every 30 s. The stdout diagnostics and
    // Prometheus counters keep their existing per-event cadence.
    std::map<std::string, Nanos> risk_audit_last;
    const auto risk_audit = [&](const std::string& eng_name, const char* gate,
                                const std::string& text) {
        const Nanos t = now_ns();
        std::string key = eng_name;
        key += '|';
        key += gate;
        const auto it = risk_audit_last.find(key);
        if (it != risk_audit_last.end() &&
            t - it->second < 30000000000LL)
            return;
        risk_audit_last[key] = t;
        char line[160];
        std::snprintf(line, sizeof(line), "RISK %s: %s", gate, text.c_str());
        ui_audit(hft::UiAudit_Reject, eng_name, line);
    };

    // S20/S22: schedule diagnostics (additive mappings), transition audit and
    // Close All queue. The gate blocks NEW entries only; exits always run.
    std::vector<hft::ScheduleState> last_schedule_states(
        1 + live_schedule_profiles.size(), hft::ScheduleState::Disabled);
    Nanos last_schedule_publish = 0;
    std::vector<std::string> schedule_close_profiles;
    const auto schedule_publish = [&]() {
        const Nanos ns = now_ns();
        if (ns - last_schedule_publish < 1000000000LL) return;
        last_schedule_publish = ns;

        hft::UiScheduleBlobV2 blob2{};
        blob2.ts_ns = static_cast<std::uint64_t>(ns);
        std::size_t total = 1 + live_schedule_profiles.size();
        if (total > hft::kUiScheduleMaxProfiles)
            total = hft::kUiScheduleMaxProfiles;
        for (std::size_t i = 0; i < total; ++i) {
            const hft::ScheduleConfig& sc =
                i == 0 ? live_global_schedule
                       : live_schedule_profiles[i - 1].schedule;
            const std::string label =
                i == 0 ? std::string("global")
                       : live_schedule_profiles[i - 1].name;
            const hft::ScheduleState st =
                hft::schedule_state_at(sc, ns);
            if (st != last_schedule_states[i]) {
                const hft::ScheduleState prev =
                    last_schedule_states[i];
                last_schedule_states[i] = st;
                if (prev != hft::ScheduleState::Disabled ||
                    st != hft::ScheduleState::Disabled) {
                    char nextbuf[24] = "-";
                    const Nanos nxt =
                        hft::schedule_next_change_ns(sc, ns);
                    if (nxt > 0) {
                        const std::tm tm = hft::schedule_gmtime(
                            static_cast<std::time_t>(
                                nxt / 1000000000LL));
                        std::snprintf(nextbuf, sizeof(nextbuf),
                                      "%02d:%02d UTC", tm.tm_hour,
                                      tm.tm_min);
                    }
                    char text[160];
                    std::snprintf(
                        text, sizeof(text),
                        "schedule [%s] %s - entries %s (next %s)",
                        label.c_str(),
                        hft::schedule_state_text(st),
                        st == hft::ScheduleState::Open ? "OPEN"
                                                       : "BLOCKED",
                        nextbuf);
                    std::string audit_engine = "scheduler";
                    if (i != 0) audit_engine += ":" + label;
                    ui_audit(hft::UiAudit_System,
                             audit_engine, text);
                    std::printf("SCHEDULE %s\n", text);
                    const bool enters_blocked =
                        st == hft::ScheduleState::Closed ||
                        st == hft::ScheduleState::Blackout ||
                        st == hft::ScheduleState::Holiday;
                    if (sc.enabled && sc.close_all && enters_blocked &&
                        (prev == hft::ScheduleState::Open ||
                         prev == hft::ScheduleState::Disabled ||
                         prev == hft::ScheduleState::Invalid)) {
                        schedule_close_profiles.push_back(label);
                        std::printf(
                            "SCHEDULE [%s] close all queued\n",
                            label.c_str());
                    }
                }
            }

            hft::UiScheduleProfileV2& row = blob2.profiles[i];
            std::snprintf(row.name, sizeof(row.name), "%s",
                          label.c_str());
            row.enabled = sc.enabled ? 1 : 0;
            row.zone = static_cast<std::int32_t>(sc.zone);
            row.state = static_cast<std::int32_t>(st);
            row.start_min = sc.start_min;
            row.end_min = sc.end_min;
            row.days_mask = sc.days_mask;
            row.close_all = sc.close_all ? 1 : 0;
            std::uint32_t holiday_count = sc.holiday_count;
            if (holiday_count > hft::kUiScheduleHolidayCap)
                holiday_count = hft::kUiScheduleHolidayCap;
            row.holiday_count = holiday_count;
            for (std::uint32_t h = 0; h < holiday_count; ++h)
                row.holidays[h] =
                    hft::schedule_holiday_encode(sc.holidays[h]);
            row.next_change_ns =
                static_cast<std::int64_t>(
                    hft::schedule_next_change_ns(sc, ns));
            std::int32_t linked = 0;
            for (const auto& inst :
                 instance_registry.entries()) {
                const std::string& link = inst->scheduler();
                if ((i == 0 && (link.empty() || link == "global")) ||
                    (i != 0 && link == label))
                    ++linked;
            }
            row.instance_count = linked;
        }
        blob2.profile_count = static_cast<std::int32_t>(total);
        blob2.instance_count = static_cast<std::int32_t>(
            instance_registry.size());
        ui_schedule_v2_publisher.publish(blob2);

        hft::UiScheduleBlob blob{};
        blob.ts_ns = static_cast<std::uint64_t>(ns);
        blob.enabled = live_global_schedule.enabled ? 1 : 0;
        blob.state = static_cast<std::int32_t>(
            hft::schedule_state_at(live_global_schedule, ns));
        blob.next_change_ns = hft::schedule_next_change_ns(
            live_global_schedule, ns);
        blob.start_min = live_global_schedule.start_min;
        blob.end_min = live_global_schedule.end_min;
        blob.days_mask = live_global_schedule.days_mask;
        blob.news_count = live_global_schedule.news_count;
        for (std::uint32_t i = 0; i < blob.news_count; ++i)
            blob.news[i] = live_global_schedule.news[i];
        ui_schedule_publisher.publish(blob);
    };

    const auto bind_order = [&](std::uint64_t id, SymbolEngine* eng) {
        order_owner_[id] = eng;
        eng->orders_sent++;
        ++orders_sent_local;
        metrics_snap.orders_sent.fetch_add(1, std::memory_order_relaxed);
        metrics_snap.sym_orders[eng->slot].fetch_add(1, std::memory_order_relaxed);
    };

    // TwoLeg hedge: the sibling engine trading the other venue of the same
    // symbol. A hedge pair is one position: arming and closing it must never
    // be decided by one leg alone, or a winning leg can close naked while the
    // losing sibling remains exposed.
    const auto twin_engine = [&](SymbolEngine* e) -> SymbolEngine* {
        if (e == nullptr) return nullptr;
        // S14: a MultiLeg spread freezes its partner at pair-lock time; the
        // static slow/legB asymmetry below only applies to classic TwoLeg.
        if (e->pair_partner != nullptr) return e->pair_partner;
        if (e->stg_type != "twoleg" || !e->hedge_mirror)
            return nullptr;
        const std::uint32_t mirror_venue =
            e->trade_venue == cfg.slow_venue_id ? cfg.legb_venue_id
                                                : cfg.slow_venue_id;
        for (const auto& e2 : engines)
            if (e2.get() != e && e2->symbol == e->symbol &&
                e2->stg_type == "twoleg" &&
                e2->trade_venue == mirror_venue)
                return e2.get();
        return nullptr;
    };

    // P0 watchdog arm on every send
    const auto send_tracked = [&](const OrderRequest& in, SymbolEngine* e) {
        OrderRequest o = in;
        if (e != nullptr)
            hft::apply_execution_policy(e->exec_policy, o);
        if (e != nullptr && o.position_id != 0 && e->spec_fill_blocked &&
            o.fill_policy != hft::FillPolicy::Auto) {
            // S12 fail-safe: never let GC/market movement be trapped because
            // the configured ENTRY fill mode is absent on the close path.
            o.fill_policy = hft::FillPolicy::Auto;
            static Nanos last_spec_fill_warn = 0;
            const Nanos warn_now = now_ns();
            if (warn_now - last_spec_fill_warn > 2000000000LL) {
                last_spec_fill_warn = warn_now;
                std::printf("SPEC  [%s] close fill fallback Auto "
                            "(exec_fill=%s unsupported)\n",
                            e->name.c_str(),
                            hft::fill_policy_name(e->exec_policy.fill));
            }
        }
        const auto id = venue->send_order(o);
        if (id != 0 && e != nullptr) {
            last_order_activity_ns = now_ns();
            reaper.arm(id, now_ns(), e->symbol.c_str());
            ojournal.append_send(id, o.symbol, o.side, o.qty, o.limit_price,
                                 o.venue_id, now_ns());
            resting_orders[id] = (o.type != OrderType::Market);
            Px expected = o.limit_price;
            if (expected <= 0) {
                const auto qit = venue_quotes.find(o.venue_id);
                if (qit != venue_quotes.end())
                    expected = o.side == Side::Buy ? qit->second.ask
                                                   : qit->second.bid;
            }
            order_ref[id] = expected;
            order_side[id] = o.side;
            order_is_exit[id] = o.position_id != 0; // close leg vs entry
            order_type[id] = o.side == Side::Buy
                                 ? (o.position_id != 0 ? "buy-close"
                                                       : "buy-open")
                                 : (o.position_id != 0 ? "sell-close"
                                                       : "sell-open");
            order_venue_of[id] = o.venue_id;
            venue_stats[o.venue_id].orders++;
            if (trace) trace->on_order(id, e->name, o, now_ns());
            {
                hft::ComplianceEvent ce{};
                ce.ts_ns = now_ns();
                ce.kind = 1;
                ce.order_id = id;
                ce.engine = e->name;
                ce.symbol = o.symbol;
                ce.side = o.side;
                ce.qty = o.qty;
                ce.price = o.limit_price;
                ce.venue = o.venue_id;
                ce.status = o.position_id != 0 ? "SENT_CLOSE" : "SENT_ENTRY";
                clog.append(ce);
                const std::string alert = surv.on_order(ce.ts_ns, ce.symbol,
                                                        ce.side, ce.venue);
                if (!alert.empty()) {
                    std::printf("ALERT  %s\n", alert.c_str());
                    ce.kind = 4;
                    ce.status = alert;
                    clog.append(ce);
                }
            }
        }
        return id;
    };

    // Close EVERY open ticket of an engine (close-by-position — the only
    // reliable close on hedging accounts). Tickets stay in open_pos until a
    // broker FILLED/PARTIAL_FILL report proves the close; a rejected close
    // only clears its in-flight marker so the next pass can retry.
    // Returns false when at least one ticket could not even be dispatched.
    const auto close_all_positions = [&](SymbolEngine* eng,
                                         const char* reason) -> bool {
        if (eng->open_pos.empty()) return true;
        bool all_ok = true;
        const Side        pside = eng->keeper.side();
        const Px          px    = eng->last_trade_px != 0
                                      ? eng->last_trade_px
                                      : eng->keeper.avg_entry();
        for (const auto& [ticket, vol] : eng->open_pos) {
            if (std::find(eng->closing_tickets.begin(),
                          eng->closing_tickets.end(),
                          ticket) != eng->closing_tickets.end()) {
                continue;
            }
            OrderRequest o{};
            o.venue_id    = ticket_venue.count(ticket) ? ticket_venue[ticket]
                                                     : eng->trade_venue;
            o.side        = pside == Side::Buy ? Side::Sell : Side::Buy;
            o.qty         = vol;
            o.limit_price = px;
            o.type        = OrderType::Market;
            o.tif         = TimeInForce::IOC;
            o.created_ns  = now_ns();
            o.position_id = ticket;
            std::strncpy(o.symbol, (eng->wire_symbol.empty() ? eng->symbol : eng->wire_symbol).c_str(), sizeof(o.symbol) - 1);
            const auto id = send_tracked(o, eng);
            if (id != 0) {
                bind_order(id, eng);
                eng->keeper.register_order(id, /*is_exit=*/true, o.side,
                                           o.qty, px);
                eng->closing_tickets.push_back(ticket);
                CloseOrderRef cref{};
                cref.eng = eng;
                cref.ticket = ticket;
                cref.entry_px = eng->keeper.avg_entry();
                cref.requested_px = px;
                cref.entry_side = pside;
                cref.close_side = o.side;
                cref.qty = o.qty;
                cref.entry_ns = eng->entry_filled_ns;
                cref.sent_ns = now_ns();
                cref.entry_latency_ms = eng->entry_latency_ms;
                cref.entry_slip_pts = eng->entry_slip_pts;
                cref.exit_slip_target_pts = eng->exit_slip_pts;
                cref.edge_pts = eng->entry_edge_pts;
                cref.gap_pts = eng->strat != nullptr
                                   ? eng->strat->dev_metric()
                                   : 0.0;
                cref.venue = o.venue_id;
                std::snprintf(cref.reason, sizeof(cref.reason), "%s", reason);
                std::snprintf(cref.symbol, sizeof(cref.symbol), "%s",
                              eng->symbol.c_str());
                close_orders[id] = cref;
                eng->closes++;
                metrics_snap.sym_closes[eng->slot].fetch_add(
                    1, std::memory_order_relaxed);
                std::printf("CLOSE sent [%s] %s @ %s  pos=%llu id=%llu (%s)\n",
                            eng->name.c_str(),
                            lots_to_string(o.qty).c_str(),
                            px_to_string(px).c_str(),
                            static_cast<unsigned long long>(ticket),
                            static_cast<unsigned long long>(id), reason);
                            ui_audit(hft::UiAudit_Close, eng->name, reason);
            } else {
                eng->close_retry_ns = now_ns() + 1000000000LL;
                all_ok = false;
            }
        }
        return all_ok;
    };

    // Targeted close of ONE position ticket (orphan revert): the EA derives
    // the close direction from the position itself — the side here is a hint.
    const auto close_one_ticket = [&](SymbolEngine* eng, std::uint64_t ticket,
                                      Lots vol, const char* reason) -> bool {
        if (eng == nullptr || ticket == 0) return false;
        if (std::find(eng->closing_tickets.begin(),
                      eng->closing_tickets.end(),
                      ticket) != eng->closing_tickets.end())
            return true; // already in flight
        OrderRequest o{};
        o.venue_id    = ticket_venue.count(ticket) ? ticket_venue[ticket]
                                                     : eng->trade_venue;
        o.side        = eng->keeper.side() == Side::Buy ? Side::Sell : Side::Buy;
        o.qty         = vol;
        o.type        = OrderType::Market;
        o.tif         = TimeInForce::IOC;
        o.created_ns  = now_ns();
        o.position_id = ticket;
        std::strncpy(o.symbol, (eng->wire_symbol.empty() ? eng->symbol : eng->wire_symbol).c_str(), sizeof(o.symbol) - 1);
        const auto id = send_tracked(o, eng);
        if (id == 0) return false;
        bind_order(id, eng);
        eng->keeper.register_order(id, /*is_exit=*/true, o.side, o.qty,
                                   eng->last_trade_px);
        eng->closing_tickets.push_back(ticket);
        CloseOrderRef cref{};
        cref.eng = eng;
        cref.ticket = ticket;
        cref.entry_px = eng->keeper.avg_entry();
        cref.requested_px = eng->last_trade_px;
        cref.entry_side = eng->keeper.side();
        cref.close_side = o.side;
        cref.qty = o.qty;
        cref.entry_ns = eng->entry_filled_ns;
        cref.sent_ns = now_ns();
        cref.entry_latency_ms = eng->entry_latency_ms;
        cref.entry_slip_pts = eng->entry_slip_pts;
        cref.exit_slip_target_pts = eng->exit_slip_pts;
        cref.edge_pts = eng->entry_edge_pts;
        cref.gap_pts = eng->strat != nullptr ? eng->strat->dev_metric() : 0.0;
        cref.venue = o.venue_id;
        std::snprintf(cref.reason, sizeof(cref.reason), "%s", reason);
        std::snprintf(cref.symbol, sizeof(cref.symbol), "%s",
                      eng->symbol.c_str());
        close_orders[id] = cref;
        eng->closes++;
        metrics_snap.sym_closes[eng->slot].fetch_add(1, std::memory_order_relaxed);
        std::printf("REVERT sent [%s] %s pos=%llu id=%llu (%s)\n",
                    eng->name.c_str(), lots_to_string(vol).c_str(),
                    static_cast<unsigned long long>(ticket),
                    static_cast<unsigned long long>(id), reason);
        return true;
    };

    const auto publish_trade_row =
        [&](SymbolEngine* eng, const CloseOrderRef& ref,
            const ExecutionReport& rep, double realized_delta) {
        if (eng == nullptr || !ui_trade_publisher.valid() ||
            rep.avg_price <= 0)
            return;
        hft::UiTradeRow row{};
        const Nanos close_ns = rep.done_ns > 0 ? rep.done_ns : now_ns();
        row.close_ns = static_cast<std::uint64_t>(close_ns);
        row.open_ns = static_cast<std::uint64_t>(
            ref.entry_ns > 0 ? ref.entry_ns : 0);
        row.entry_px = ref.entry_px;
        row.exit_px = rep.avg_price;
        row.requested_px = ref.requested_px;
        row.lots = ref.qty > 0 ? ref.qty : rep.filled_qty;
        row.side = static_cast<std::int32_t>(ref.entry_side);
        row.venue = static_cast<std::int32_t>(ref.venue);
        row.pnl_currency = realized_delta;
        row.entry_slip_pts = static_cast<double>(ref.entry_slip_pts);
        if (ref.requested_px > 0 && eng->point_px > 0) {
            const double adverse =
                ref.close_side == Side::Buy
                    ? static_cast<double>(rep.avg_price - ref.requested_px)
                    : static_cast<double>(ref.requested_px - rep.avg_price);
            row.exit_slip_pts =
                adverse > 0.0
                    ? adverse / static_cast<double>(eng->point_px)
                    : 0.0;
        }
        if (ref.entry_px > 0 && eng->point_px > 0) {
            const double diff =
                ref.entry_side == Side::Buy
                    ? static_cast<double>(rep.avg_price - ref.entry_px)
                    : static_cast<double>(ref.entry_px - rep.avg_price);
            row.pnl_points = diff / static_cast<double>(eng->point_px);
        }
        row.exec_entry_ms = ref.entry_latency_ms;
        row.exec_exit_ms =
            rep.latency_ns > 0
                ? static_cast<double>(rep.latency_ns) / 1e6
                : 0.0;
        if (row.open_ns > 0 && row.close_ns >= row.open_ns) {
            row.hold_ms =
                static_cast<double>(row.close_ns - row.open_ns) / 1e6;
        }
        row.gap_pts = ref.gap_pts;
        std::snprintf(row.engine, sizeof(row.engine), "%s",
                      eng->name.c_str());
        std::snprintf(row.symbol, sizeof(row.symbol), "%s", ref.symbol);
        std::snprintf(row.reason, sizeof(row.reason), "%s", ref.reason);
        ui_trade_publisher.publish(row);
    };

    // own open tickets. This only runs when no order/close/pair is moving, so
    // ordinary entry and exit races never look like a discrepancy.
    const auto broker_book_mismatch =
        [&](const hft::TerminalSnapshot& snap, Nanos now) -> bool {
        hft::BookReconcileContext ctx{};
        for (const auto& e : engines)
            if (e->symbol == snap.symbol) ctx.symbol_known = true;
        ctx.orders_moving = !algo_queue.empty() || !hedge_pairs.empty() ||
                            !resting_orders.empty();

        std::vector<hft::BookEntry> book;
        for (const auto& e : engines) {
            if (e->symbol != snap.symbol) continue;
            // A complete AUDIT snapshot is broker truth. A close marker that
            // is still unconfirmed is reconciled by emergency_flatten below
            // (stale ticket dropped, live ticket re-closed), not by hiding the
            // mismatch until the marker disappears.
            if (e->keeper.busy(now)) {
                ctx.book_busy = true;
                break;
            }
            const bool has_side = e->keeper.open();
            for (const auto& op : e->open_pos) {
                hft::BookEntry entry{};
                entry.ticket   = op.first;
                entry.lots     = op.second;
                entry.side     = has_side ? e->keeper.side() : Side::Buy;
                entry.has_side = has_side;
                entry.engine   = e->name;
                book.push_back(std::move(entry));
            }
        }

        const hft::BookReconcileResult result =
            hft::reconcile_book(snap, ctx, book);
        for (const auto& issue : result.issues) {
            const char* engine = issue.engine.empty()
                ? snap.symbol.c_str() : issue.engine.c_str();
            switch (issue.kind) {
            case hft::BookIssueKind::Missing:
                std::printf("EMERGENCY missing ticket=%llu [%s] book=%s broker=0\n",
                            static_cast<unsigned long long>(issue.ticket),
                            engine,
                            lots_to_string(issue.expected_lots).c_str());
                break;
            case hft::BookIssueKind::Volume:
                std::printf("EMERGENCY volume ticket=%llu [%s] book=%s broker=%s\n",
                            static_cast<unsigned long long>(issue.ticket),
                            engine,
                            lots_to_string(issue.expected_lots).c_str(),
                            lots_to_string(issue.actual_lots).c_str());
                break;
            case hft::BookIssueKind::Side:
                std::printf("EMERGENCY side ticket=%llu [%s] book=%d broker=%d\n",
                            static_cast<unsigned long long>(issue.ticket),
                            engine,
                            static_cast<int>(issue.expected_side),
                            issue.actual_type == 0
                                ? static_cast<int>(Side::Buy)
                                : static_cast<int>(Side::Sell));
                break;
            case hft::BookIssueKind::Unknown:
                std::printf("EMERGENCY unknown ticket=%llu [%s] broker=%s\n",
                            static_cast<unsigned long long>(issue.ticket),
                            snap.symbol.c_str(),
                            lots_to_string(issue.actual_lots).c_str());
                break;
            }
        }
        return result.mismatch;
    };

    const auto emergency_flatten =
        [&](const hft::TerminalSnapshot& snap, Nanos now) {
        const Nanos hold_ns = static_cast<Nanos>(
            cfg.emergency_resume_sec * 1e9);

        std::vector<hft::BookEntry> book;
        std::unordered_map<std::uint64_t, SymbolEngine*> owner_by_ticket;
        for (const auto& e : engines) {
            if (e->symbol != snap.symbol) continue;
            for (const auto& op : e->open_pos) {
                if (owner_by_ticket.count(op.first) == 0)
                    owner_by_ticket[op.first] = e.get();
                hft::BookEntry entry{};
                entry.ticket = op.first;
                entry.lots   = op.second;
                entry.engine = e->name;
                book.push_back(std::move(entry));
            }
        }
        const hft::EmergencyResetPlan reset =
            hft::plan_emergency_reset(snap, book, now, hold_ns);
        if (!reset.active) return;

        std::printf("EMERGENCY %s: broker/book mismatch - close all + "
                    "pause entries %.0fs\n",
                    snap.symbol.c_str(), cfg.emergency_resume_sec);
        ui_audit(hft::UiAudit_Reject, snap.symbol,
                 "EMERGENCY broker/book mismatch - close all + pause");

        // A resting order not in the ticket snapshot could fill after the
        // reset: cancel before flattening, then forget the watchdog books.
        // The id maps stay: a late REPORT for another symbol must still find
        // its owner instead of silently losing the fill.
        for (const auto& [oid, resting] : resting_orders)
            if (resting) venue->cancel_order(oid);
        cancel_algo_plans("emergency reconciler");
        hedge_pairs.clear();
        reaper.clear();
        resting_orders.clear();

        // Broker truth: tickets still open. Known tickets are closed through
        // the tracked path so the FILLED report updates the book; unknown
        // tickets (left over from manual trading or another instance) get a
        // direct close with no local owner.
        std::unordered_map<std::uint64_t, bool> broker_tickets;
        for (const auto& tt : snap.tickets)
            if (tt.ticket != 0 && tt.lots > 0)
                broker_tickets[tt.ticket] = true;

        for (const auto& entry : reset.close_known) {
            const auto oit = owner_by_ticket.find(entry.ticket);
            if (oit == owner_by_ticket.end()) continue;
            SymbolEngine* owner = oit->second;
            if (close_one_ticket(owner, entry.ticket, entry.lots,
                                 "emergency flatten"))
                continue;
            // Send failed: keep the ticket in the book and let the next
            // exit pass retry after the pause.
            owner->close_retry_ns = now + 1000000000LL;
            std::printf("EMERGENCY close dispatch failed t=%llu [%s]\n",
                        static_cast<unsigned long long>(entry.ticket),
                        owner->name.c_str());
        }
        for (const auto& tt : reset.close_unknown) {
            OrderRequest co{};
            co.venue_id    = tt.venue_id != 0 ? tt.venue_id : cfg.slow_venue_id;
            co.side        = tt.type == 0 ? Side::Sell : Side::Buy;
            co.qty         = tt.lots;
            co.limit_price = tt.price;
            co.type        = OrderType::Market;
            co.tif         = TimeInForce::IOC;
            co.created_ns  = now;
            co.position_id = tt.ticket;
            std::strncpy(co.symbol, snap.symbol.c_str(),
                         sizeof(co.symbol) - 1);
            const auto oid = venue->send_order(co);
            std::printf("EMERGENCY close UNKNOWN t=%llu venue=%u qty=%s id=%llu\n",
                        static_cast<unsigned long long>(tt.ticket),
                        static_cast<unsigned>(co.venue_id),
                        lots_to_string(co.qty).c_str(),
                        static_cast<unsigned long long>(oid));
        }
        last_order_activity_ns = now;

        for (const auto& e : engines) {
            if (e->symbol != snap.symbol) continue;
            e->emergency_resume_ns = reset.resume_ns;

            // Drop book tickets the broker no longer reports (closed before
            // the snapshot or by an earlier close pass).
            for (auto oi = e->open_pos.begin(); oi != e->open_pos.end();) {
                if (broker_tickets.count(oi->first) != 0) {
                    ++oi;
                    continue;
                }
                journal.append_close(e->symbol, oi->first, now);
                const auto pv = ticket_venue.find(oi->first);
                if (pv != ticket_venue.end())
                    protections.erase({pv->second, oi->first});
                protections.erase({e->trade_venue, oi->first});
                ticket_venue.erase(oi->first);
                std::printf("EMERGENCY stale %s t=%llu removed\n",
                            e->name.c_str(),
                            static_cast<unsigned long long>(oi->first));
                oi = e->open_pos.erase(oi);
            }
            for (auto ci = e->closing_tickets.begin();
                 ci != e->closing_tickets.end();) {
                if (broker_tickets.count(*ci) == 0)
                    ci = e->closing_tickets.erase(ci);
                else
                    ++ci;
            }

            // A pending close report must still be able to update the book:
            // keep pair/ticket state until the broker confirms the fill.
            if (!e->open_pos.empty() || !e->closing_tickets.empty()) {
                std::printf(
                    "EMERGENCY flatten in flight [%s] open=%zu close=%zu\n",
                    e->name.c_str(), e->open_pos.size(),
                    e->closing_tickets.size());
                continue;
            }

            // Confirmed flat: journal the pair and reset every strategy flag.
            if (e->pair_id != 0)
                journal.append_pair_close(e->pair_id, now);
            e->pair_id      = 0;
            e->pair_armed   = false;
            e->pair_locked  = false;
            e->close_allowed_ns = 0;
            e->entry_filled_ns  = 0;
            e->entry_latency_ms = 0.0;
            e->entry_slip_pts   = 0;
            e->entry_edge_pts   = 0;
            e->exit_slip_pts    = 0;
            e->smart_close_fired = false;
            e->pair_partner     = nullptr;
            e->hidden_primary   = false;
            e->hidden_hedge     = false;
            e->hidden_released  = false;
            e->hidden_release_ns = 0;
            e->keeper.reset_position();
            metrics_snap.sym_net_lots[e->slot].store(
                0, std::memory_order_relaxed);
            if (e->stg_type == "hidden") {
                if (auto* oh = dynamic_cast<OneLegHiddenStrategy*>(
                        e->strat.get()))
                    oh->end_pair();
            } else if (e->stg_type == "twoleg" && e->multi_leg) {
                if (auto* ml = dynamic_cast<MultiLegSpreadStrategy*>(
                        e->strat.get()))
                    ml->end_pair();
            } else if (e->stg_type == "twoleg") {
                if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                        e->strat.get()))
                    tl->end_pair();
            }
            std::printf("EMERGENCY book reset [%s] entries paused %.0fs\n",
                          e->name.c_str(), cfg.emergency_resume_sec);
            ui_audit(hft::UiAudit_System, e->name,
                     "EMERGENCY broker mismatch - flat, entries paused");
        }
        recon_latch_until = now + hold_ns;
    };

    // S22: live scheduler edits from the additive UI sidecar. Every command
    // is validated fail-closed; a bad window leaves the previous live config
    // untouched. Overrides are process-memory only, never repo config.
    const auto drain_schedule_edits = [&]() {
        hft::UiScheduleEditCmd cmd{};
        while (ui_schedule_edit_reader.valid() &&
               ui_schedule_edit_reader.read_next(cmd)) {
            if (cmd.kind == hft::UiScheduleEditApplyProfile) {
                const std::string name = cmd.profile;
                const bool is_global =
                    name.empty() || name == "global";
                if (!is_global && !schedule_profile_declared(name)) {
                    ui_audit(hft::UiAudit_System, "scheduler",
                             "EDIT refused - undeclared profile '" +
                                 name + "'");
                    continue;
                }
                const bool window_ok =
                    cmd.start_min >= 0 && cmd.start_min < 1440 &&
                    cmd.end_min >= 0 && cmd.end_min < 1440;
                const bool days_ok =
                    cmd.days_mask != 0 &&
                    (cmd.days_mask & ~hft::kScheduleAllDays) == 0;
                const bool zone_ok =
                    cmd.zone >= static_cast<int>(
                                    hft::ScheduleZone::Utc) &&
                    cmd.zone <= static_cast<int>(
                                    hft::ScheduleZone::London);
                const bool holidays_ok =
                    cmd.holiday_count <= hft::kUiScheduleHolidayCap;
                bool dates_ok = holidays_ok;
                for (std::uint32_t h = 0;
                     dates_ok && h < cmd.holiday_count; ++h) {
                    hft::HolidayDay day{};
                    if (!hft::schedule_holiday_decode(
                            cmd.holidays[h], day))
                        dates_ok = false;
                }
                if (!window_ok || !days_ok || !zone_ok || !dates_ok) {
                    ui_audit(hft::UiAudit_System, "scheduler",
                             "EDIT refused - invalid calendar fields");
                    std::printf(
                        "SCHEDULE [%s] edit refused: invalid fields\n",
                        name.empty() ? "global" : name.c_str());
                    continue;
                }
                hft::ScheduleConfig updated{};
                updated.enabled = cmd.enabled != 0;
                updated.valid = true;
                updated.start_min = cmd.start_min;
                updated.end_min = cmd.end_min;
                updated.days_mask = cmd.days_mask;
                updated.zone =
                    static_cast<hft::ScheduleZone>(cmd.zone);
                updated.close_all = cmd.close_all != 0;
                updated.holiday_count = cmd.holiday_count;
                for (std::uint32_t h = 0;
                     h < cmd.holiday_count; ++h) {
                    hft::HolidayDay day{};
                    (void)hft::schedule_holiday_decode(
                        cmd.holidays[h], day);
                    updated.holidays[h] = day;
                }
                bool applied = is_global;
                if (is_global) {
                    live_global_schedule = updated;
                } else {
                    for (auto& profile : live_schedule_profiles) {
                        if (profile.name != name) continue;
                        profile.schedule = updated;
                        applied = true;
                        break;
                    }
                }
                if (!applied) {
                    ui_audit(hft::UiAudit_System, "scheduler",
                             "EDIT refused - profile not found");
                    continue;
                }
                char summary[192];
                std::snprintf(
                    summary, sizeof(summary),
                    "LIVE %s zone=%s window=%02d:%02d-%02d:%02d "
                    "days=0x%02x close_all=%s",
                    updated.enabled ? "on" : "off",
                    hft::schedule_zone_text(updated.zone),
                    updated.start_min / 60, updated.start_min % 60,
                    updated.end_min / 60, updated.end_min % 60,
                    static_cast<unsigned>(updated.days_mask),
                    updated.close_all ? "on" : "off");
                std::printf("SCHEDULE [%s] %s\n",
                            name.empty() ? "global" : name.c_str(),
                            summary);
                ui_audit(hft::UiAudit_System, "scheduler",
                         std::string(name.empty() ? "global"
                                                  : name.c_str()) +
                             " " + summary);
            } else if (cmd.kind ==
                       hft::UiScheduleEditAssignInstance) {
                const std::string target = cmd.instance;
                const std::string link = cmd.profile;
                const std::string normalized =
                    link.empty() ? std::string("global") : link;
                if (!schedule_profile_declared(normalized)) {
                    ui_audit(hft::UiAudit_System, "scheduler",
                             "LINK refused - undeclared profile");
                    continue;
                }
                hft::StrategyInstance* inst =
                    instance_registry.find(target);
                if (inst == nullptr) {
                    ui_audit(hft::UiAudit_System, "scheduler",
                             "LINK refused - unknown tab '" +
                                 target + "'");
                    continue;
                }
                inst->preset_mut().scheduler = normalized;
                inst->preset_mut().state =
                    hft::instance_state_name(inst->state());
                if (cfg.preset_autosave &&
                    !inst->preset_path().empty()) {
                    std::string save_error;
                    if (!inst->preset().save_file(
                            inst->preset_path(), &save_error))
                        std::printf(
                            "WARN preset %s not saved: %s\n",
                            inst->preset_path().c_str(),
                            save_error.c_str());
                }
                const std::string text =
                    target + " -> " + normalized;
                std::printf("SCHEDULE link %s\n", text.c_str());
                ui_audit(hft::UiAudit_System, "scheduler", text);
            }
        }
    };

    TickData tick;
    bool ui_stop_requested = false;
    while (true) {
        if (ui_stop_requested) break;
        ui_publish();
        schedule_publish();
        drain_schedule_edits();
        if (trace) {
            static Nanos last_trace_summary_ns = 0;
            const Nanos tn = now_ns();
            if (last_trace_summary_ns == 0 ||
                tn - last_trace_summary_ns >= 30000000000LL) {
                last_trace_summary_ns = tn;
                trace->flush_summary();
            }
        }
        if (!schedule_close_profiles.empty()) {
            const std::vector<std::string> targets =
                std::move(schedule_close_profiles);
            schedule_close_profiles.clear();
            for (const std::string& profile : targets) {
                const std::string reason =
                    "schedule close all [" + profile + "]";
                for (const auto& e : engines) {
                    if (e->open_pos.empty()) continue;
                    const std::string link =
                        schedule_link_of(e->instance);
                    if (link != profile) continue;
                    close_all_positions(e.get(), reason.c_str());
                }
            }
        }

        // supervisor heartbeat (1 s cadence, atomic-ish rewrite)
        if (!cfg.heartbeat_path.empty()) {
            static Nanos last_hb = 0;
            const Nanos hb_now = now_ns();
            if (hb_now - last_hb >= 1000000000LL) {
                last_hb = hb_now;
                std::FILE* hb = std::fopen(cfg.heartbeat_path.c_str(), "wb");
                if (hb != nullptr) {
                    std::fprintf(hb, "%lld %lld\n",
                                 static_cast<long long>(hb_now),
                                 static_cast<long long>(hb_now - t_start_ns));
                    std::fclose(hb);
                }
            }
        }

        // S12: apply broker contract specs as each EA reports them. Volume
        // sizing below uses these exact min/max/step values; an explicitly
        // configured S11 fill mode the terminal does not support blocks NEW
        // entries instead of firing orders the broker must reject.
        hft::SymbolSpec broker_spec{};
        while (venue->take_symbol_spec(broker_spec)) {
            if (!broker_spec.valid()) continue;
            for (const auto& e : engines) {
                if (e->symbol != broker_spec.symbol ||
                    e->trade_venue != broker_spec.venue_id)
                    continue;
                e->spec_known         = true;
                e->spec_digits        = broker_spec.digits;
                e->spec_point         = broker_spec.point;
                e->spec_min_lots      = broker_spec.min_lots;
                e->spec_max_lots      = broker_spec.max_lots;
                e->spec_lot_step      = broker_spec.lot_step;
                e->spec_stops_points  = broker_spec.stops_points;
                e->spec_freeze_points = broker_spec.freeze_points;
                e->spec_fill_modes    = broker_spec.fill_modes;
                e->spec_fill_blocked =
                    e->exec_policy.fill != hft::FillPolicy::Auto &&
                    !broker_spec.supports_fill(e->exec_policy.fill);
                std::printf(
                    "SPEC  [%s] digits=%d point=%s lots=%s..%s step=%s "
                    "stops=%d freeze=%d fills=0x%x exec_fill=%s%s\n",
                    e->name.c_str(), broker_spec.digits,
                    px_to_string(broker_spec.point).c_str(),
                    lots_to_string(broker_spec.min_lots).c_str(),
                    lots_to_string(broker_spec.max_lots).c_str(),
                    lots_to_string(broker_spec.lot_step).c_str(),
                    broker_spec.stops_points,
                    broker_spec.freeze_points,
                    static_cast<unsigned>(broker_spec.fill_modes),
                    fill_policy_name(e->exec_policy.fill),
                    e->spec_fill_blocked ? " | entries BLOCKED" : "");
                if (e->spec_fill_blocked) {
                    ui_audit(hft::UiAudit_System, e->name,
                             "S12 broker fill mode unsupported - entries blocked");
                }
                // Poin 3b: persist the broker SPEC per symbol so the UI cFIX
                // symbol editor can auto-fill point (and show digits/lot rules)
                // from the real broker instead of the operator guessing.
                // Append "symbol|point|digits|min|max|step"; the UI keeps the
                // last row per symbol. Best-effort.
                {
                    std::error_code sp_ec;
                    std::filesystem::create_directories("state", sp_ec);
                    std::ofstream sp_out("state/broker_spec.txt",
                                         std::ios::app);
                    if (sp_out)
                        sp_out << e->symbol << '|'
                               << px_to_string(broker_spec.point) << '|'
                               << broker_spec.digits << '|'
                               << lots_to_string(broker_spec.min_lots) << '|'
                               << lots_to_string(broker_spec.max_lots) << '|'
                               << lots_to_string(broker_spec.lot_step) << '\n';
                }
                const Px cfg_point = static_cast<Px>(std::llround(
                    cfg.point * static_cast<double>(PX_SCALE)));
                if (cfg_point != broker_spec.point) {
                    std::printf(
                        "WARN  [%s] strategy point=%s broker point=%s — "
                        "gap/SL keep the strategy unit (broker points per "
                        "strategy point=%.2f)\n",
                        e->name.c_str(), px_to_string(cfg_point).c_str(),
                        px_to_string(broker_spec.point).c_str(),
                        broker_spec.point > 0
                            ? static_cast<double>(cfg_point) /
                                  static_cast<double>(broker_spec.point)
                            : 0.0);
                }
                const double broker_point =
                    static_cast<double>(broker_spec.point) /
                    static_cast<double>(PX_SCALE);
                std::printf(
                    "ECON  [%s] venue=%u contract=%.2f "
                    "usd/strategy-point/lot=%.4f usd/broker-point/lot=%.4f\n",
                    e->name.c_str(),
                    static_cast<unsigned>(e->trade_venue),
                    e->contract_size,
                    hft::usd_per_point_per_lot(e->contract_size, cfg.point),
                    hft::usd_per_point_per_lot(e->contract_size,
                                               broker_point));
            }
        }

        // UI->engine command drain (one command per loop pass; never blocks)
        ui_publisher.drain_commands([&](const hft::UiCommand& c) {
            const auto find_engine = [&](const char* nm) -> SymbolEngine* {
                if (nm == nullptr || nm[0] == '\0') return nullptr;
                for (const auto& e : engines)
                    if (e->name == nm) return e.get();
                return nullptr;
            };
            const auto persist_instance = [&](SymbolEngine* e) {
                if (e == nullptr || e->instance == nullptr ||
                    !cfg.preset_autosave || cfg.preset_dir.empty())
                    return;
                const std::string path =
                    e->instance->preset_path().empty()
                        ? hft::instance_preset_path(cfg.preset_dir, e->name)
                        : e->instance->preset_path();
                e->instance->set_preset_path(path);
                std::string save_error;
                if (!e->instance->preset().save_file(path, &save_error))
                    std::puts(("WARN  preset " + path +
                               " not saved: " + save_error).c_str());
            };
            // A hedge is one position, so its lifecycle follows the pair: a
            // targeted START/STOP must reach every leg of that symbol. The
            // predicate mirrors the flatten pair-scope block below; pair_partner
            // cannot be used here because it is only set once a pair fills.
            const auto pair_scope_engine = [](const SymbolEngine* target,
                                              const SymbolEngine* other) {
                if (target == nullptr || other == nullptr) return false;
                if (other == target) return true;
                const bool paired =
                    target->stg_type == "twoleg" || target->hidden_mode ||
                    target->multi_leg || target->hidden_primary ||
                    target->hidden_hedge;
                return paired && other->symbol == target->symbol;
            };
            const auto for_pair_scope =
                [&](SymbolEngine* target, auto&& action) {
                if (target == nullptr) return 0;
                int touched = 0;
                for (const auto& e : engines) {
                    if (!pair_scope_engine(target, e.get())) continue;
                    action(e.get());
                    ++touched;
                }
                return touched;
            };
            switch (c.kind) {
                case hft::UiCmdStrategyStart: {
                    SymbolEngine* e = find_engine(c.engine);
                    if (e != nullptr) {
                        const auto start_one = [&](SymbolEngine* x) {
                            if (x->instance != nullptr) {
                                const hft::Nanos sinst = hft::now_ns();
                                if (x->instance->state() ==
                                    hft::InstanceState::Paused)
                                    x->instance->resume(sinst);
                                else if (x->instance->state() ==
                                         hft::InstanceState::Stopped)
                                    x->instance->start(sinst);
                            }
                            x->stopped = false;
                            x->paused = false;
                            persist_instance(x);
                            ui_audit(hft::UiAudit_System, x->name,
                                     "START (UI)");
                        };
                        const int legs = for_pair_scope(e, start_one);
                        if (legs > 1)
                            std::puts(("UI    START " + e->name +
                                       " (pair, " + std::to_string(legs) +
                                       " legs)").c_str());
                        else
                            std::puts(("UI    START " + e->name).c_str());
                    }
                    break;
                }
                case hft::UiCmdStrategyStop: {
                    SymbolEngine* e = find_engine(c.engine);
                    if (e != nullptr) {
                        const auto stop_one = [&](SymbolEngine* x) {
                            if (x->instance != nullptr)
                                x->instance->stop(hft::now_ns());
                            x->stopped = true;
                            x->paused = false;
                            persist_instance(x);
                            ui_audit(hft::UiAudit_System, x->name,
                                     "STOP (UI) - exits continue");
                        };
                        const int legs = for_pair_scope(e, stop_one);
                        if (legs > 1)
                            std::puts(("UI    STOP " + e->name +
                                       " (pair, " + std::to_string(legs) +
                                       " legs; open legs still managed)")
                                          .c_str());
                        else
                            std::puts(("UI    STOP " + e->name +
                                       " (open legs still managed)").c_str());
                        cancel_algo_plans("stop");
                    }
                    break;
                }
                case hft::UiCmdFlattenAll: {
                    SymbolEngine* target = find_engine(c.engine);
                    if (c.engine[0] != '\0' && target == nullptr) {
                        // Never widen a targeted flatten into "everything":
                        // a mistyped/stale target must be a visible no-op.
                        std::printf("UI    FLATTEN ignored: unknown engine '%s'\n",
                                    c.engine);
                        ui_audit(hft::UiAudit_System, c.engine,
                                 "FLATTEN ignored - unknown engine");
                        break;
                    }
                    if (target == nullptr) {
                        std::printf("UI    FLATTEN ALL\n");
                        ui_audit(hft::UiAudit_System, "", "FLATTEN ALL (UI)");
                    } else {
                        std::printf("UI    FLATTEN %s\n", target->name.c_str());
                        ui_audit(hft::UiAudit_System, target->name,
                                 "FLATTEN (UI)");
                    }
                    for (const auto& e : engines) {
                        if (e->open_pos.empty()) continue;
                        // Any paired strategy is one unit: flattening a
                        // single leg would leave the book naked.
                        const bool pair_scope =
                            target != nullptr &&
                            (target->stg_type == "twoleg" ||
                             target->hidden_mode || target->multi_leg ||
                             target->hidden_primary ||
                             target->hidden_hedge);
                        const bool selected =
                            target == nullptr || e.get() == target ||
                            (pair_scope &&
                             e->symbol == target->symbol);
                        if (!selected) continue;
                        close_all_positions(e.get(), target == nullptr
                                                       ? "flatten all (UI)"
                                                       : (e.get() == target
                                                              ? "flatten (UI)"
                                                              : "flatten pair (UI)"));
                    }
                    cancel_algo_plans("flatten");
                    break;
                }
                case hft::UiCmdPauseEntries: {
                    SymbolEngine* target = find_engine(c.engine);
                    if (target == nullptr) {
                        entries_paused = true;
                        std::puts("UI    entries PAUSED");
                        ui_audit(hft::UiAudit_System, "", "entries PAUSED (UI)");
                        cancel_algo_plans("paused");
                        break;
                    }
                    if (target->instance != nullptr &&
                        target->instance->state() == hft::InstanceState::Running) {
                        target->instance->pause(hft::now_ns());
                    }
                    target->stopped = true;
                    target->paused = true;
                    persist_instance(target);
                    std::puts(("UI    PAUSE " + target->name).c_str());
                    ui_audit(hft::UiAudit_System, target->name,
                             "PAUSE (UI) - exits continue");
                    break;
                }
                case hft::UiCmdResumeEntries: {
                    SymbolEngine* target = find_engine(c.engine);
                    if (target == nullptr) {
                        entries_paused = false;
                        std::puts("UI    entries RESUMED");
                        ui_audit(hft::UiAudit_System, "", "entries RESUMED (UI)");
                        break;
                    }
                    if (target->instance != nullptr) {
                        if (target->instance->state() == hft::InstanceState::Paused)
                            target->instance->resume(hft::now_ns());
                        else if (target->instance->state() == hft::InstanceState::Stopped)
                            target->instance->start(hft::now_ns());
                    }
                    target->stopped = false;
                    target->paused = false;
                    persist_instance(target);
                    std::puts(("UI    RESUME " + target->name).c_str());
                    ui_audit(hft::UiAudit_System, target->name,
                             "RESUME (UI)");
                    break;
                }
                case hft::UiCmdEngineShutdown: {
                    ui_stop_requested = true;
                    // Defense in depth: even if a future edit moves the loop
                    // break, no new entry may be evaluated after this point.
                    entries_paused = true;
                    std::puts("UI    STOP requested (graceful engine "
                              "shutdown; entries blocked)");
                    ui_audit(hft::UiAudit_System, "",
                             "STOP requested by UI - shutting down; "
                             "entries blocked");
                    break;
                }
                default: break;
            }
        });
        // The v2 drain above is the only STOP path. Break immediately after
        // it, before the v3 pass, probe, reconciler or tick, so a stop request
        // can never be followed by one more entry in the same iteration.
        if (ui_stop_requested) break;

        // S26: additive per-tab commands from hft_ui_bridge_v3. A missing or
        // stale v3 mapping is a no-op; v2 above stays the only required path.
        ui_instance_publisher.drain_commands(
            [&](const hft::UiInstanceCommandV3& c) {
                if (c.kind == hft::UiInstanceCmdNoneV3) return;
                SymbolEngine* tab = nullptr;
                for (const auto& e : engines)
                    if (c.instance[0] != '\0' && e->name == c.instance) {
                        tab = e.get();
                        break;
                    }
                const char* op = "CMD";
                switch (c.kind) {
                    case hft::UiInstanceCmdStartV3: op = "START"; break;
                    case hft::UiInstanceCmdStopV3: op = "STOP"; break;
                    case hft::UiInstanceCmdPauseV3: op = "PAUSE"; break;
                    case hft::UiInstanceCmdResumeV3: op = "RESUME"; break;
                    case hft::UiInstanceCmdSavePresetV3: op = "SAVE"; break;
                    case hft::UiInstanceCmdLoadPresetV3: op = "LOAD"; break;
                    case hft::UiInstanceCmdCloneV3: op = "CLONE"; break;
                    case hft::UiInstanceCmdFlattenV3: op = "FLATTEN"; break;
                    default: break;
                }
                if (tab == nullptr || tab->instance == nullptr) {
                    std::printf("UI3   %s ignored: unknown tab '%s'\n", op,
                                static_cast<const char*>(c.instance));
                    return;
                }
                const auto save_tab = [&](SymbolEngine* who) {
                    SymbolEngine* x = who != nullptr ? who : tab;
                    if (!cfg.preset_autosave || x == nullptr ||
                        x->instance == nullptr)
                        return;
                    std::string path = x->instance->preset_path();
                    if (path.empty()) {
                        if (cfg.preset_dir.empty()) return;
                        path = hft::instance_preset_path(cfg.preset_dir,
                                                         x->name);
                    }
                    x->instance->set_preset_path(path);
                    x->instance->preset_mut().state =
                        hft::instance_state_name(x->instance->state());
                    std::string save_error;
                    if (!x->instance->preset().save_file(path,
                                                         &save_error))
                        std::printf("WARN  [%s] preset %s not saved: %s\n",
                                    x->name.c_str(), path.c_str(),
                                    save_error.c_str());
                };
                // The v3 tab Start/Stop must agree with the v2 processor button:
                // a pair is one position, so its lifecycle reaches every leg of
                // that symbol. Pause/Resume stay per-tab (operator hold).
                const auto pair_scope_tab = [&](SymbolEngine* other) {
                    if (other == nullptr || other == tab) return false;
                    const bool paired =
                        tab->stg_type == "twoleg" || tab->hidden_mode ||
                        tab->multi_leg || tab->hidden_primary ||
                        tab->hidden_hedge;
                    return paired && other->symbol == tab->symbol;
                };
                switch (c.kind) {
                    case hft::UiInstanceCmdStartV3: {
                        if (tab->instance->state() ==
                            hft::InstanceState::Running) {
                            std::printf("UI3   START %s: already running\n",
                                        tab->name.c_str());
                            break;
                        }
                        const auto start_one = [&](SymbolEngine* x) {
                            if (x->instance->state() ==
                                hft::InstanceState::Paused)
                                x->instance->resume(hft::now_ns());
                            else
                                x->instance->start(hft::now_ns());
                            x->stopped = false;
                            x->paused = false;
                            save_tab(x);
                            ui_audit(hft::UiAudit_System, x->name,
                                     "START (UI v3)");
                        };
                        start_one(tab);
                        int legs = 1;
                        for (const auto& e : engines)
                            if (pair_scope_tab(e.get())) {
                                start_one(e.get());
                                ++legs;
                            }
                        std::printf("UI3   START %s%s\n", tab->name.c_str(),
                                    legs > 1 ? " (pair)" : "");
                        break;
                    }
                    case hft::UiInstanceCmdStopV3: {
                        const auto stop_one = [&](SymbolEngine* x) {
                            x->instance->stop(hft::now_ns());
                            x->stopped = true;
                            x->paused = false;
                            save_tab(x);
                            ui_audit(hft::UiAudit_System, x->name,
                                     "STOP (UI v3) - exits continue");
                        };
                        stop_one(tab);
                        int legs = 1;
                        for (const auto& e : engines)
                            if (pair_scope_tab(e.get())) {
                                stop_one(e.get());
                                ++legs;
                            }
                        std::printf(
                            "UI3   STOP %s%s (open legs still managed)\n",
                            tab->name.c_str(), legs > 1 ? " (pair)" : "");
                        break;
                    }
                    case hft::UiInstanceCmdPauseV3: {
                        if (tab->instance->state() !=
                            hft::InstanceState::Running) {
                            std::printf(
                                "UI3   PAUSE refused %s: tab is %s\n",
                                tab->name.c_str(),
                                hft::instance_state_name(
                                    tab->instance->state()));
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "PAUSE refused - not running");
                            break;
                        }
                        tab->instance->pause(hft::now_ns());
                        tab->stopped = true;
                        tab->paused = true;
                        save_tab(tab);
                        std::printf("UI3   PAUSE %s\n",
                                    tab->name.c_str());
                        ui_audit(hft::UiAudit_System, tab->name,
                                 "PAUSE (UI v3)");
                        break;
                    }
                    case hft::UiInstanceCmdResumeV3: {
                        if (tab->instance->state() ==
                            hft::InstanceState::Paused)
                            tab->instance->resume(hft::now_ns());
                        else if (tab->instance->state() ==
                                 hft::InstanceState::Stopped)
                            tab->instance->start(hft::now_ns());
                        tab->stopped = false;
                        tab->paused = false;
                        save_tab(tab);
                        std::printf("UI3   RESUME %s\n",
                                    tab->name.c_str());
                        ui_audit(hft::UiAudit_System, tab->name,
                                 "RESUME (UI v3)");
                        break;
                    }
                    case hft::UiInstanceCmdSavePresetV3: {
                        if (cfg.preset_dir.empty() &&
                            tab->instance->preset_path().empty()) {
                            std::printf(
                                "UI3   SAVE refused %s: preset_dir is "
                                "empty\n", tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "SAVE refused - no preset_dir");
                            break;
                        }
                        if (tab->instance->preset_path().empty())
                            tab->instance->set_preset_path(
                                hft::instance_preset_path(cfg.preset_dir,
                                                          tab->name));
                        tab->instance->preset_mut().state =
                            hft::instance_state_name(
                                tab->instance->state());
                        std::string save_error;
                        if (!tab->instance->preset().save_file(
                                tab->instance->preset_path(), &save_error)) {
                            std::printf("UI3   SAVE failed %s: %s\n",
                                        tab->name.c_str(),
                                        save_error.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "SAVE preset failed");
                            break;
                        }
                        std::printf("UI3   SAVE %s -> %s\n",
                                    tab->name.c_str(),
                                    tab->instance->preset_path().c_str());
                        ui_audit(hft::UiAudit_System, tab->name,
                                 "SAVE preset (UI v3)");
                        break;
                    }
                    case hft::UiInstanceCmdLoadPresetV3: {
                        if (tab->instance->state() !=
                            hft::InstanceState::Stopped) {
                            std::printf(
                                "UI3   LOAD refused %s: stop the tab "
                                "first\n", tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - tab not stopped");
                            break;
                        }
                        if (tab->keeper.open() ||
                            !tab->open_pos.empty() ||
                            !tab->closing_tickets.empty() ||
                            tab->keeper.busy(hft::now_ns()) ||
                            tab->keeper.fills() != 0 ||
                            tab->closes != 0 ||
                            tab->keeper.realized_pnl() != 0.0 ||
                            tab->keeper.realized_points() != 0.0) {
                            std::printf(
                                "UI3   LOAD refused %s: position or "
                                "trade history would be reset - clone "
                                "the tab instead\n",
                                tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - position/history");
                            break;
                        }
                        bool shared_engine = false;
                        for (const auto& other : engines)
                            if (other.get() != tab &&
                                other->pair_partner == tab)
                                shared_engine = true;
                        if (shared_engine || tab->pair_partner != nullptr ||
                            tab->hidden_mode || tab->multi_leg) {
                            std::printf(
                                "UI3   LOAD refused %s: pair/hidden "
                                "engine state is shared\n",
                                tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - shared pair state");
                            break;
                        }
                        if (std::find(ml_engines.begin(), ml_engines.end(),
                                      tab) != ml_engines.end()) {
                            std::printf(
                                "UI3   LOAD refused %s: online-learning "
                                "tab, restart required\n",
                                tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - online learning");
                            break;
                        }
                        std::string fname =
                            c.arg[0] != '\0'
                                ? std::string(c.arg)
                                : hft::instance_preset_filename(tab->name);
                        if (fname.find('/') != std::string::npos ||
                            fname.find('\\') != std::string::npos ||
                            fname.find("..") != std::string::npos) {
                            std::printf(
                                "UI3   LOAD refused %s: invalid preset "
                                "filename '%s'\n",
                                tab->name.c_str(), fname.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - invalid filename");
                            break;
                        }
                        const std::string load_path =
                            cfg.preset_dir.empty()
                                ? fname
                                : (std::filesystem::path(cfg.preset_dir) /
                                   fname)
                                      .string();
                        hft::InstancePreset loaded;
                        std::string load_error;
                        if (!loaded.load_file(load_path, &load_error) ||
                            !loaded.validate(&load_error)) {
                            std::printf(
                                "UI3   LOAD failed %s: %s\n",
                                tab->name.c_str(), load_error.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD failed - invalid preset");
                            break;
                        }
                        if (loaded.instance != tab->name) {
                            std::printf(
                                "UI3   LOAD refused %s: preset names "
                                "tab '%s'\n",
                                tab->name.c_str(),
                                loaded.instance.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - preset name");
                            break;
                        }
                        if (loaded.symbol != tab->symbol) {
                            std::printf(
                                "UI3   LOAD refused %s: preset symbol "
                                "%s differs\n",
                                tab->name.c_str(),
                                loaded.symbol.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - preset symbol");
                            break;
                        }
                        if (!loaded.can_rebuild_live()) {
                            std::printf(
                                "UI3   LOAD refused %s: pair strategy "
                                "cannot be rebuilt live\n",
                                tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - pair strategy");
                            break;
                        }
                        if (loaded.strategy != tab->stg_type) {
                            std::printf(
                                "UI3   LOAD refused %s: preset strategy "
                                "'%s' differs from tab '%s'\n",
                                tab->name.c_str(),
                                loaded.strategy.c_str(),
                                tab->stg_type.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - strategy differs");
                            break;
                        }
                        if (!schedule_profile_declared(loaded.scheduler)) {
                            std::printf(
                                "UI3   LOAD refused %s: scheduler link "
                                "'%s' is not declared\n",
                                tab->name.c_str(),
                                loaded.scheduler.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD refused - unknown scheduler");
                            break;
                        }
                        std::string build_error;
                        auto rebuilt = build_preset_engine(
                            loaded, limits, cfg, provider_registry,
                            symbol_names, tab->slot, &build_error);
                        if (rebuilt == nullptr) {
                            std::printf(
                                "UI3   LOAD failed %s: %s\n",
                                tab->name.c_str(),
                                build_error.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "LOAD failed - strategy build");
                            break;
                        }
                        hft::StrategyInstance* identity = tab->instance;
                        IStrategy* old_strat = tab->strat.get();
                        scheduler.remove(old_strat);
                        engine_by_strat.erase(old_strat);
                        SymbolEngine* fresh = nullptr;
                        for (auto& pe : engines)
                            if (pe.get() == tab) {
                                pe = std::move(rebuilt);
                                fresh = pe.get();
                                break;
                            }
                        if (fresh == nullptr) {
                            scheduler.add(tab->symbol, old_strat, 0);
                            engine_by_strat[old_strat] = tab;
                            std::printf(
                                "WARN  [%s] preset swap failed\n",
                                tab->name.c_str());
                            break;
                        }
                        fresh->stopped = true;
                        fresh->paused = false;
                        fresh->instance = identity;
                        identity->preset_mut() = loaded;
                        identity->preset_mut().state = "stopped";
                        identity->set_preset_path(load_path);
                        scheduler.add(fresh->symbol,
                                      fresh->strat.get(), 0);
                        engine_by_strat[fresh->strat.get()] = fresh;
                        metrics_snap.sym_active[fresh->slot].store(
                            1, std::memory_order_relaxed);
                        std::printf(
                            "UI3   LOAD %s <- %s (%s, stopped)\n",
                            fresh->name.c_str(), load_path.c_str(),
                            fresh->stg_type.c_str());
                        ui_audit(hft::UiAudit_System, fresh->name,
                                 "LOAD preset (UI v3)");
                        break;
                    }
                    case hft::UiInstanceCmdCloneV3: {
                        const std::string new_name = c.arg;
                        if (new_name.empty()) {
                            std::printf(
                                "UI3   CLONE refused %s: target name "
                                "is empty\n",
                                tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE refused - empty name");
                            break;
                        }
                        if (!hft::instance_name_valid(new_name)) {
                            std::printf(
                                "UI3   CLONE refused %s: invalid target "
                                "'%s'\n",
                                tab->name.c_str(), new_name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE refused - invalid name");
                            break;
                        }
                        if (instance_registry.find(new_name) != nullptr) {
                            std::printf(
                                "UI3   CLONE refused %s: tab '%s' "
                                "already exists\n",
                                tab->name.c_str(), new_name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE refused - duplicate name");
                            break;
                        }
                        if (cfg.preset_dir.empty()) {
                            std::printf(
                                "UI3   CLONE refused %s: preset_dir is "
                                "empty\n",
                                tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE refused - no preset_dir");
                            break;
                        }
                        if (instance_registry.size() >=
                                static_cast<std::size_t>(
                                    cfg.max_instances) ||
                            slot_i >= hft::kMaxMetricSymbols) {
                            std::printf(
                                "UI3   CLONE refused %s: instance/slot "
                                "cap reached\n",
                                tab->name.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE refused - cap reached");
                            break;
                        }
                        hft::InstancePreset copied =
                            tab->instance->preset();
                        copied.instance = new_name;
                        copied.state = "stopped";
                        copied.scheduler = "global";
                        const auto slash = new_name.find('/');
                        if (slash != std::string::npos &&
                            slash + 1 < new_name.size())
                            copied.group = new_name.substr(slash + 1);
                        std::string clone_error;
                        if (!copied.validate(&clone_error) ||
                            !copied.can_rebuild_live()) {
                            std::printf(
                                "UI3   CLONE refused %s->%s: %s\n",
                                tab->name.c_str(),
                                new_name.c_str(),
                                clone_error.empty()
                                    ? "pair strategy"
                                    : clone_error.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE refused - invalid preset");
                            break;
                        }
                        auto extra = build_preset_engine(
                            copied, limits, cfg, provider_registry,
                            symbol_names, slot_i, &clone_error);
                        if (extra == nullptr || !extra->strat) {
                            std::printf(
                                "UI3   CLONE failed %s->%s: %s\n",
                                tab->name.c_str(), new_name.c_str(),
                                clone_error.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE failed - build");
                            break;
                        }
                        hft::StrategyInstance* created =
                            instance_registry.add(copied, hft::now_ns(),
                                                  &clone_error);
                        if (created == nullptr) {
                            std::printf(
                                "UI3   CLONE failed %s->%s: %s\n",
                                tab->name.c_str(), new_name.c_str(),
                                clone_error.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE failed - registry");
                            break;
                        }
                        const std::string clone_path =
                            hft::instance_preset_path(cfg.preset_dir,
                                                      new_name);
                        if (!copied.save_file(clone_path, &clone_error)) {
                            instance_registry.remove(new_name);
                            std::printf(
                                "UI3   CLONE failed %s->%s: %s\n",
                                tab->name.c_str(), new_name.c_str(),
                                clone_error.c_str());
                            ui_audit(hft::UiAudit_System, tab->name,
                                     "CLONE failed - preset save");
                            break;
                        }
                        extra->stopped = true;
                        extra->paused = false;
                        extra->instance = created;
                        created->set_preset_path(clone_path);
                        scheduler.add(extra->symbol,
                                      extra->strat.get(), 0);
                        engine_by_strat[extra->strat.get()] =
                            extra.get();
                        metrics_snap.sym_active[extra->slot].store(
                            1, std::memory_order_relaxed);
                        std::printf(
                            "UI3   CLONE %s -> %s (stopped)\n",
                            tab->name.c_str(), new_name.c_str());
                        ui_audit(hft::UiAudit_System, new_name,
                                 "CLONE (UI v3) - stopped");
                        engines.push_back(std::move(extra));
                        ++slot_i;
                        break;
                    }
                    case hft::UiInstanceCmdFlattenV3: {
                        const bool pair_scope =
                            tab->stg_type == "twoleg" ||
                            tab->hidden_mode || tab->multi_leg;
                        for (const auto& e : engines) {
                            if (e->open_pos.empty()) continue;
                            const bool selected =
                                e.get() == tab ||
                                (pair_scope && e->symbol == tab->symbol);
                            if (!selected) continue;
                            close_all_positions(
                                e.get(), e.get() == tab
                                             ? "flatten tab (UI v3)"
                                             : "flatten pair (UI v3)");
                        }
                        cancel_algo_plans("flatten");
                        std::printf("UI3   FLATTEN %s\n",
                                    tab->name.c_str());
                        ui_audit(hft::UiAudit_System, tab->name,
                                 "FLATTEN (UI v3)");
                        break;
                    }
                    default: break;
                }
            });
        // S5: drive the external-provider execution probe. It runs even when
        // no market tick arrives, because the EA reports are the clock here.
        if (probe_venue != nullptr) {
            execution_probe.step(now_ns(), *probe_venue,
                                 probe_venue->ea_connected());
            metrics_snap.exec_probe_ready.store(
                execution_probe.ready() ? 1 : 0, std::memory_order_relaxed);
            metrics_snap.exec_probe_blocked.store(
                execution_probe.blocked() ? 1 : 0,
                std::memory_order_relaxed);
            metrics_snap.exec_probe_runs.store(execution_probe.runs(),
                                               std::memory_order_relaxed);
            metrics_snap.exec_probe_slow.store(
                execution_probe.slow_runs(), std::memory_order_relaxed);
            metrics_snap.exec_probe_failures.store(
                execution_probe.failures(), std::memory_order_relaxed);
            metrics_snap.exec_probe_open_us.store(
                static_cast<std::int64_t>(std::llround(
                    execution_probe.last_open_ms() * 1000.0)),
                std::memory_order_relaxed);
            metrics_snap.exec_probe_close_us.store(
                static_cast<std::int64_t>(std::llround(
                    execution_probe.last_close_ms() * 1000.0)),
                std::memory_order_relaxed);
        }

        if (recon_enabled) {
            const Nanos rn = now_ns();
            const Nanos interval_ns = static_cast<Nanos>(
                cfg.emergency_reconciler_sec * 1e9);
            const Nanos timeout_ns = interval_ns * 2;
            if (!rec_done || rn < recon_latch_until) {
                recon_waiting = false;
            } else if (recon_waiting &&
                       rn - recon_request_ns > timeout_ns) {
                std::printf("EMERGENCY audit timeout %s - retry\n",
                            recon_symbol.c_str());
                recon_waiting = false;
            } else if (!recon_waiting && rn >= recon_next_ns) {
                const bool busy =
                    !algo_queue.empty() || !hedge_pairs.empty() ||
                    !resting_orders.empty() || reaper.size() > 0;
                bool engine_busy = false;
                for (const auto& e : engines)
                    if (!e->closing_tickets.empty() ||
                        e->keeper.busy(rn))
                        engine_busy = true;
                if (busy || engine_busy || rec_syms.empty() ||
                    !executors_ready()) {
                    recon_next_ns = rn + 250000000LL;
                } else {
                    recon_symbol =
                        rec_syms[recon_sym_index++ % rec_syms.size()];
                    recon_request_ns = rn;
                    recon_waiting    = true;
                    recon_next_ns    = rn + interval_ns;
                    venue->request_audit(recon_symbol.c_str());
                }
            }
        }

        // Market Watch names for the Strategy Trading symbol dropdown. The
        // terminal is the only source of truth for broker suffixes, so the UI
        // must never guess them. Requested once on attach and refreshed slowly;
        // a venue that does not answer leaves complete=0 and the UI says the
        // live list is unavailable instead of inventing names.
        {
            static Nanos next_symbol_list_ns = 0;
            const Nanos sn = now_ns();
            hft::EaSymbolList list{};
            if (sn >= next_symbol_list_ns) {
                next_symbol_list_ns = sn + 30000000000LL; // 30 s
                venue->request_symbol_list();
            }
            // cTrade/cFIX legs have no EA to ask: the subscription list IS the
            // live symbol set. Publish the wire keys (55=) that the session
            // actually subscribed — in discovery mode that is every candidate
            // id as "F<id>", otherwise the id paired with the strategy symbol.
            if ((cfg.mode == "cfix" || cfg.mode == "cfix-demo") &&
                cfix_quote_session != nullptr &&
                cfix_quote_session->subscribed()) {
                static bool cfix_list_sent = false;
                if (!cfix_list_sent) {
                    hft::EaSymbolList fl{};
                    fl.venue_id = cfg.fast_venue_id != 0 ? cfg.fast_venue_id
                                                         : cfg.slow_venue_id;
                    fl.venue_note = "cFIX";
                    for (const auto& kv : cfix_quote_session->subscribed_symbols())
                        fl.symbols.push_back(kv.first);
                    if (!fl.symbols.empty()) {
                        fl.complete = true;
                        fl.ts_ns = sn;
                        hft::EaSymbolList drain{};
                        while (venue->take_symbol_list(drain)) {
                        } // EA answers (if any) must not overwrite this row
                        // Feed the cFIX list through the same row update the
                        // EA answers use (note, active wire, publish).
                        list = std::move(fl);
                        do {
                            hft::UiSymbolVenue* row = nullptr;
                            for (std::uint32_t i = 0; i < ui_symbols_blob.venue_count; ++i)
                                if (ui_symbols_blob.venues[i].venue_id == list.venue_id)
                                    row = &ui_symbols_blob.venues[i];
                            if (row == nullptr &&
                                ui_symbols_blob.venue_count < hft::kUiSymbolVenues) {
                                row = &ui_symbols_blob.venues[
                                    ui_symbols_blob.venue_count++];
                                *row = hft::UiSymbolVenue{};
                                row->venue_id = list.venue_id;
                            }
                            if (row != nullptr) {
                                row->count = 0;
                                row->complete = list.complete ? 1 : 0;
                                row->ts_ns = list.ts_ns;
                                std::snprintf(row->note, sizeof(row->note), "%s",
                                              list.venue_note.c_str());
                                const std::size_t nc =
                                    list.symbols.size() < hft::kUiSymbolsPerVenue
                                        ? list.symbols.size()
                                        : hft::kUiSymbolsPerVenue;
                                for (std::size_t i = 0; i < nc; ++i)
                                    std::snprintf(row->names[i],
                                                  hft::kUiSymbolNameLen, "%s",
                                                  list.symbols[i].c_str());
                                row->count = static_cast<std::int32_t>(nc);
                                ui_symbols_blob.ts_ns = sn;
                                ui_symbols_publisher.publish(ui_symbols_blob);
                                std::printf("cfix symbols :%u %zu id(s) "
                                            "subscribed\n",
                                            static_cast<unsigned>(list.venue_id),
                                            list.symbols.size());
                            }
                        } while (false);
                    }
                    cfix_list_sent = true;
                }
            }
            while (venue->take_symbol_list(list)) {
                if (list.venue_id == 0) continue;
                hft::UiSymbolVenue* row = nullptr;
                for (std::uint32_t i = 0; i < ui_symbols_blob.venue_count; ++i)
                    if (ui_symbols_blob.venues[i].venue_id == list.venue_id)
                        row = &ui_symbols_blob.venues[i];
                if (row == nullptr &&
                    ui_symbols_blob.venue_count < hft::kUiSymbolVenues) {
                    row = &ui_symbols_blob.venues[
                        ui_symbols_blob.venue_count++];
                    *row = hft::UiSymbolVenue{};
                    row->venue_id = list.venue_id;
                }
                if (row == nullptr) continue;
                row->count = 0;
                row->complete = list.complete ? 1 : 0;
                row->ts_ns = list.ts_ns;
                std::snprintf(row->note, sizeof(row->note), "%s",
                              list.venue_note.c_str());
                const std::size_t n =
                    list.symbols.size() < hft::kUiSymbolsPerVenue
                        ? list.symbols.size()
                        : hft::kUiSymbolsPerVenue;
                for (std::size_t i = 0; i < n; ++i)
                    std::snprintf(row->names[i], hft::kUiSymbolNameLen, "%s",
                                  list.symbols[i].c_str());
                row->count = static_cast<std::int32_t>(n);
                // Record the wire symbol this venue is actually using; the UI
                // shows it next to the leg instead of re-deriving it.
                const std::string& used_wire =
                    list.venue_id == cfg.slow_venue_id
                        ? wire_a
                        : (list.venue_id == cfg.legb_venue_id ? wire_b
                                                              : wire_a);
                std::snprintf(row->active_wire, hft::kUiSymbolNameLen, "%s",
                              used_wire.empty() ? canonical_symbol.c_str()
                                                : used_wire.c_str());
                ui_symbols_blob.ts_ns = sn;
                ui_symbols_publisher.publish(ui_symbols_blob);

                // A configured wire symbol the terminal does not list is worth
                // a warning, but never fatal: the list can arrive late, and an
                // old EA answers nothing at all.
                if (list.complete && !list.venue_note.empty() &&
                    !wire_a.empty() && list.venue_id == cfg.slow_venue_id &&
                    !hft::ui_symbol_venue_has(*row, wire_a.c_str()))
                    std::printf("WARN  symbol: wire A '%s' not in terminal "
                                "Market Watch (%zu names)\n",
                                wire_a.c_str(), list.symbols.size());
                if (list.complete && !wire_b.empty() &&
                    list.venue_id == cfg.legb_venue_id &&
                    !hft::ui_symbol_venue_has(*row, wire_b.c_str()))
                    std::printf("WARN  symbol: wire B '%s' not in terminal "
                                "Market Watch (%zu names)\n",
                                wire_b.c_str(), list.symbols.size());
            }
        }

        // S8 bracket outcomes: protect_position() only proves the frame was
        // written. A broker rejection is logged and the internal TP/SL stays
        // authoritative; the engine never treats a rejected bracket as live.
        while (true) {
            hft::ProtectResult pr{};
            if (!venue->take_protect_result(pr)) break;
            SymbolEngine* peng = nullptr;
            for (const auto& e : engines)
                if (e && e->trade_venue == pr.venue_id) { peng = e.get(); break; }
            const std::uint64_t ticket = pr.ticket;
            if (pr.ok) {
                const auto pit = protections.find({pr.venue_id, ticket});
                if (pit != protections.end()) {
                    ProtectState& ps = pit->second;
                    ps.last_send = now_ns();
                    // The terminal clamps SL/TP to its stops level, so the
                    // level actually live can differ from the one requested.
                    // Record broker truth; otherwise a later breakeven or
                    // trailing decision compares against a level that was
                    // never placed and re-sends the same rejected bracket.
                    const bool moved =
                        (pr.sl_px > 0 && pr.sl_px != ps.sl_px) ||
                        (pr.tp_px > 0 && pr.tp_px != ps.tp_px);
                    if (pr.sl_px > 0) ps.sl_px = pr.sl_px;
                    if (pr.tp_px > 0) ps.tp_px = pr.tp_px;
                    if (moved)
                        std::printf(
                            "PROTECT [%s] t=%llu broker levels sl=%s tp=%s "
                            "(requested level clamped)\n",
                            peng != nullptr ? peng->name.c_str() : "?",
                            static_cast<unsigned long long>(ticket),
                            px_to_string(ps.sl_px).c_str(),
                            px_to_string(ps.tp_px).c_str());
                }
                std::printf("PROTECT [%s] t=%llu accepted\n",
                            peng != nullptr ? peng->name.c_str() : "?",
                            static_cast<unsigned long long>(ticket));
                ui_audit(hft::UiAudit_System, peng != nullptr ? peng->name : "",
                         "bracket accepted by broker");
            } else {
                protections.erase({pr.venue_id, ticket});
                std::printf(
                    "PROTECT [%s] t=%llu FAILED err=%d - broker rejected; "
                    "engine TP/SL stays authoritative\n",
                    peng != nullptr ? peng->name.c_str() : "?",
                    static_cast<unsigned long long>(ticket), pr.error);
                ui_audit(hft::UiAudit_System, peng != nullptr ? peng->name : "",
                         "bracket rejected - internal exits only");
            }
        }

        while (auto rep = venue->poll_report()) {
            last_order_activity_ns = now_ns();
            SymbolEngine* eng = nullptr;
            {
                const auto it = order_owner_.find(rep->client_order_id);
                if (it != order_owner_.end()) eng = it->second;
            }
            // A broker rejection may come back with position_id=0 (async
            // ORDER_DELETE). The close-order map still identifies the exact
            // position, so release its in-flight marker and retry instead of
            // leaving the ticket stuck "closing" forever.
            if (std::strcmp(rep->status, "REJECTED") == 0 ||
                std::strcmp(rep->status, "CANCELLED") == 0) {
                const auto cot = close_orders.find(rep->client_order_id);
                if (cot != close_orders.end()) {
                    SymbolEngine* co = cot->second.eng;
                    const std::uint64_t ticket = cot->second.ticket;
                    if (co != nullptr) {
                        const auto ct = std::find(
                            co->closing_tickets.begin(),
                            co->closing_tickets.end(), ticket);
                        if (ct != co->closing_tickets.end())
                            co->closing_tickets.erase(ct);
                        co->close_retry_ns = now_ns() + 1000000000LL;
                        std::printf(
                            "CLOSE FAIL [%s] pos=%llu REJECTED - "
                            "position kept\n",
                            co->name.c_str(),
                            static_cast<unsigned long long>(ticket));
                        ui_audit(hft::UiAudit_Revert, co->name,
                                 "close rejected - position kept");
                    }
                    close_orders.erase(cot);
                }
            }
            if (eng) {
                // Store pre-update state for online learning feedback
                const double pre_realized = eng->keeper.realized_pnl();
                const bool was_open = eng->keeper.open();

                reaper.disarm(rep->client_order_id);
                resting_orders.erase(rep->client_order_id);
                const bool is_new =
                    std::strcmp(rep->status, "NEW") == 0;
                const bool is_partial =
                    std::strcmp(rep->status, "PARTIAL_FILL") == 0;
                if (is_new || is_partial) {
                    // acknowledged / partially filled: keep the watchdog
                    // armed so an unfilled order is probed or cancelled
                    reaper.arm(rep->client_order_id, now_ns(),
                               eng->symbol.c_str());
                }
                if (is_new) resting_orders[rep->client_order_id] = true;
                const auto oref = order_ref.find(rep->client_order_id);
                const auto oside = order_side.find(rep->client_order_id);
                const Side osd = oside != order_side.end() ? oside->second : eng->keeper.side();
                // Capture the order-type label NOW (the maps are erased before
                // the latency block runs): authoritative side+entry/exit from
                // send time, never a report-time guess.
                const auto ot_it = order_type.find(rep->client_order_id);
                const char* otype_label =
                    ot_it != order_type.end() ? ot_it->second : "-";
                const Px report_ref_px =
                    oref != order_ref.end() ? oref->second : 0;
                const auto oedge = order_edge.find(rep->client_order_id);
                const double report_edge_pts =
                    oedge != order_edge.end() ? oedge->second : 0.0;
                if (oref != order_ref.end() && rep->position_id != 0 &&
                    std::strcmp(rep->status, "FILLED") == 0 &&
                    rep->avg_price > 0 && oref->second > 0) {
                    const double pts = osd == Side::Buy
                        ? static_cast<double>(rep->avg_price - oref->second) /
                              static_cast<double>(eng->point_px)
                        : static_cast<double>(oref->second - rep->avg_price) /
                              static_cast<double>(eng->point_px);
                    metrics_snap.slip_sum_points.fetch_add(
                        static_cast<std::int64_t>(std::llround(pts)), std::memory_order_relaxed);
                    metrics_snap.slip_n.fetch_add(1, std::memory_order_relaxed);
                    if (eng->slip_guard.observe(pts)) {
                        metrics_snap.slip_guard_trips.fetch_add(
                            1, std::memory_order_relaxed);
                        metrics_snap.slip_guard_blocked.store(
                            1, std::memory_order_relaxed);
                        std::printf("GUARD [%s] SLIPPAGE CONTROL tripped: "
                                    "%.1fpt adverse, total above=%d consec=%d "
                                    "- new entries paused\n",
                                    eng->name.c_str(), pts,
                                    eng->slip_guard.total_above(),
                                    eng->slip_guard.consecutive_above());
                        ui_audit(hft::UiAudit_Reject, eng->name,
                                 "SLIPPAGE CONTROL tripped - entries paused");
                    }
                }
                // Phase 0 Execution Control: fill REPORT latency (send->fill).
                if (std::strcmp(rep->status, "FILLED") == 0 &&
                    rep->latency_ns > 0 && eng->exec_guard.observe(
                        static_cast<double>(rep->latency_ns) / 1e6)) {
                    metrics_snap.exec_guard_trips.fetch_add(
                        1, std::memory_order_relaxed);
                    metrics_snap.exec_guard_blocked.store(
                        1, std::memory_order_relaxed);
                    std::printf("GUARD [%s] EXECUTION CONTROL tripped: "
                                "%.1fms fill, total above=%d consec=%d "
                                "- new entries paused\n",
                                eng->name.c_str(),
                                static_cast<double>(rep->latency_ns) / 1e6,
                                eng->exec_guard.total_above(),
                                eng->exec_guard.consecutive_above());
                    ui_audit(hft::UiAudit_Reject, eng->name,
                             "EXECUTION CONTROL tripped - entries paused");
                }
                order_ref.erase(rep->client_order_id);
                order_side.erase(rep->client_order_id);
                order_type.erase(rep->client_order_id);
                order_edge.erase(rep->client_order_id);
                // ML-08: order_is_exit has done its job by now (it gated the
                // entry-only ML capture) and is never read again, so drop it on
                // the terminal report. order_owner_ is NOT erased here: the ML
                // entry capture below still resolves the owner via it.
                order_is_exit.erase(rep->client_order_id);
                ml_pending_signal.erase(rep->client_order_id);
                ojournal.append_report(rep->client_order_id, rep->status,
                                       rep->filled_qty, rep->avg_price,
                                       rep->position_id, now_ns());
                {
                    hft::ComplianceEvent ce{};
                    ce.ts_ns = now_ns();
                    ce.kind = 2;
                    ce.order_id = rep->client_order_id;
                    ce.engine = eng->name;
                    ce.symbol = eng->symbol;
                    ce.side = osd;
                    ce.qty = rep->filled_qty;
                    ce.price = rep->avg_price;
                    const auto cv = order_venue_of.find(rep->client_order_id);
                    ce.venue = cv != order_venue_of.end() ? cv->second : eng->trade_venue;
                    ce.status = rep->status;
                    ce.ticket = rep->position_id;
                    ce.latency_ns = rep->latency_ns;
                    clog.append(ce);
                    const std::string alert2 = surv.on_report(ce.ts_ns, ce.status);
                    if (!alert2.empty()) {
                        std::printf("ALERT  %s\n", alert2.c_str());
                        ce.kind = 4;
                        ce.status = alert2;
                        clog.append(ce);
                    }
                }
                {
                    const auto voit = order_venue_of.find(rep->client_order_id);
                    if (voit != order_venue_of.end()) {
                        auto& vs = venue_stats[voit->second];
                        if (std::strcmp(rep->status, "FILLED") == 0) {
                            ++vs.fills;
                            if (rep->latency_ns > 0)
                                vs.rtt_ns = vs.rtt_ns == 0.0
                                                ? static_cast<double>(rep->latency_ns)
                                                : vs.rtt_ns * 0.9 + static_cast<double>(rep->latency_ns) * 0.1;
                            if (rep->position_id != 0)
                                ticket_venue[rep->position_id] = voit->second;
                        } else if (std::strcmp(rep->status, "REJECTED") == 0) {
                            ++vs.rejects;
                        }
                        if (vs.orders > 0) {
                            vs.fill_ratio = static_cast<double>(vs.fills) / static_cast<double>(vs.orders);
                            vs.reject_ratio = static_cast<double>(vs.rejects) / static_cast<double>(vs.orders);
                        }
                        order_venue_of.erase(voit);
                    }
                }
                eng->keeper.on_report(*rep);
                if (trace) trace->on_report(*rep, eng->name);
                std::printf("EXEC  %-11s [%s] id=%llu filled=%s @ %s | pos=%s "
                            "realized=$%.2f\n",
                            rep->status, eng->name.c_str(),
                            static_cast<unsigned long long>(rep->client_order_id),
                            lots_to_string(rep->filled_qty).c_str(),
                            px_to_string(rep->avg_price).c_str(),
                            lots_to_string(eng->keeper.net_lots()).c_str(),
                            eng->keeper.realized_pnl());

                // L1/L2 blank-spot timing: split engine->EA acceptance from the
                // broker's accepted->deal. Uses EA-relative deltas (no clock
                // sync); logged after the fill is booked, never on the send
                // path. 0/absent = sync (MT4) or older EA.
                if (std::strcmp(rep->status, "FILLED") == 0 &&
                    (rep->ea_acc_dt_ms >= 0 || rep->ea_deal_dt_ms >= 0)) {
                    const double rtt_ms =
                        rep->latency_ns > 0
                            ? static_cast<double>(rep->latency_ns) / 1e6
                            : -1.0;
                    const long acc_ms = rep->ea_acc_dt_ms;
                    const long deal_ms = rep->ea_deal_dt_ms;
                    const long blank_ms =
                        (acc_ms >= 0 && deal_ms >= 0) ? (deal_ms - acc_ms) : -1;
                    // L3b: three-stage slip. send_px = engine->MT price,
                    // acc_px = EA requested/accepted price, deal_px = fill.
                    const Px send_px = report_ref_px;
                    const Px acc_px = rep->ea_acc_px;
                    const Px deal_px = rep->avg_price;
                    // Order type label captured at send time (authoritative):
                    // the per-order side/exit, not a report-time guess.
                    const char* otype = otype_label;
                    // Side-aware slip: positive = adverse (paid more on a buy /
                    // received less on a sell). Without this, buy and sell rows
                    // mix signs and look random. Skipped when a price is 0 (no
                    // reference / no accept price) instead of fabricating a
                    // huge slip against zero.
                    const auto slip_sign = [&](double dpx) -> double {
                        return osd == Side::Buy ? dpx : -dpx;
                    };
                    const double slip_net_pts =
                        (acc_px > 0 && send_px > 0 && eng->point_px > 0)
                            ? slip_sign(static_cast<double>(acc_px - send_px)) /
                                  static_cast<double>(eng->point_px)
                            : 0.0;
                    const double slip_blank_pts =
                        (deal_px > 0 && acc_px > 0 && eng->point_px > 0)
                            ? slip_sign(static_cast<double>(deal_px - acc_px)) /
                                  static_cast<double>(eng->point_px)
                            : 0.0;
                    const double slip_total_pts =
                        (deal_px > 0 && send_px > 0 && eng->point_px > 0)
                            ? slip_sign(
                                  static_cast<double>(deal_px - send_px)) /
                                  static_cast<double>(eng->point_px)
                            : 0.0;
                    // Flag rows where a price is missing so the UI/CSV shows
                    // "-" rather than a misleading 0 slip.
                    const bool slip_valid =
                        send_px > 0 && acc_px > 0 && deal_px > 0;
                    // net (engine->EA/accept) = round trip minus the time the
                    // EA spent from ORDER-receipt to the report (deal_ms).
                    // This holds for sync MT4 too: there acc==deal and blank is
                    // 0, but net must still be rtt - deal (not rtt, which would
                    // duplicate the total).
                    const double net_ms =
                        (rtt_ms >= 0 && deal_ms >= 0)
                            ? rtt_ms - static_cast<double>(deal_ms)
                            : (rtt_ms >= 0 ? rtt_ms : -1.0);
                    const Nanos send_ns =
                        (rep->latency_ns > 0 && rep->done_ns > rep->latency_ns)
                            ? rep->done_ns - rep->latency_ns
                            : 0;
                    char send_utc[24] = "-";
                    if (send_ns > 0) {
                        const std::tm tmv = hft::schedule_gmtime(
                            static_cast<std::time_t>(send_ns / 1000000000LL));
                        std::snprintf(send_utc, sizeof(send_utc),
                                      "%02d:%02d:%02d.%03lld", tmv.tm_hour,
                                      tmv.tm_min, tmv.tm_sec,
                                      static_cast<long long>(
                                          (send_ns % 1000000000LL) / 1000000LL));
                    }
                    std::printf(
                        "BLANK [%s] id=%llu send=%s rtt=%.1fms net=%.1fms "
                        "blank=%ldms send_px=%s acc_px=%s deal_px=%s "
                        "slip_net=%.1f slip_blank=%.1f slip_total=%.1f pt\n",
                        eng->name.c_str(),
                        static_cast<unsigned long long>(rep->client_order_id),
                        send_utc, rtt_ms, net_ms, blank_ms,
                        px_to_string(send_px).c_str(),
                        px_to_string(acc_px).c_str(),
                        px_to_string(deal_px).c_str(), slip_net_pts,
                        slip_blank_pts, slip_total_pts);
                    // CSV (header once) — one row per fill; the Latency subtab
                    // reads this file. Written off the send path.
                    {
                        const std::filesystem::path csv =
                            "state/exec_latency.csv";
                        std::error_code ec;
                        std::filesystem::create_directories(csv.parent_path(),
                                                            ec);
                        const bool fresh = !std::filesystem::exists(csv, ec);
                        std::ofstream f(csv, std::ios::app);
                        if (f) {
                            if (fresh)
                                f << "done_ns,send_utc,engine,symbol,id,"
                                     "rtt_ms,net_ms,accept_ms,blank_ms,deal_ms,"
                                     "send_px,acc_px,deal_px,"
                                     "slip_net_pt,slip_blank_pt,slip_total_pt,"
                                     "otype\n";
                            f << static_cast<unsigned long long>(rep->done_ns)
                              << ',' << send_utc << ',' << eng->name << ','
                              << eng->symbol << ',' << rep->client_order_id
                              << ',' << std::fixed << std::setprecision(1)
                              << rtt_ms << ',' << net_ms << ',' << acc_ms << ','
                              << blank_ms << ',' << deal_ms << ','
                              << px_to_string(send_px) << ','
                              << px_to_string(acc_px) << ','
                              << px_to_string(deal_px) << ',';
                            // Blank slip fields (not 0) when a price is
                            // missing, so the UI shows "-" and no bogus value.
                            // Keep the column count fixed (3 fields).
                            const auto emit_slip = [&](double v) {
                                if (slip_valid) f << std::setprecision(2) << v;
                            };
                            emit_slip(slip_net_pts);
                            f << ',';
                            emit_slip(slip_blank_pts);
                            f << ',';
                            emit_slip(slip_total_pts);
                            f << ',' << otype << '\n';
                        }
                    }
                    // Live UI (audit ring -> Workspace Log / Audit tab) + ring.
                    // A genuine accepted->deal window is deal_ms > acc_ms > 0.
                    // MT4 (sync) reports acc==deal: there is no split, so do
                    // NOT feed a 0 ms sample into the p95 ring (it would mask
                    // slow brokers). The MT4 latency of interest is total rtt.
                    const bool have_blank = acc_ms > 0 && deal_ms > acc_ms;
                    if (have_blank)
                        eng->blank_ring.push(
                            static_cast<std::int32_t>(blank_ms));
                    char lat[160];
                    if (have_blank) {
                        std::snprintf(
                            lat, sizeof(lat),
                            "LAT %s send=%s rtt=%.0fms accept=%ld deal=%ld "
                            "p95=%dms%s",
                            eng->symbol.c_str(), send_utc, rtt_ms, acc_ms,
                            blank_ms, static_cast<int>(eng->blank_ring.p95()),
                            eng->blank_ring.broker_slow() ? " BROKER-SLOW" : "");
                    } else {
                        // sync venue (MT4) or delta not reported: rtt only.
                        std::snprintf(
                            lat, sizeof(lat),
                            "LAT %s send=%s rtt=%.0fms sync",
                            eng->symbol.c_str(), send_utc, rtt_ms);
                    }
                    ui_audit(hft::UiAudit_Fill, eng->name, lat);
                    if (have_blank && eng->blank_ring.broker_slow() &&
                        !eng->broker_slow_warned) {
                        eng->broker_slow_warned = true;
                        ui_audit(hft::UiAudit_System, eng->name,
                                 "accepted->deal p95 > 300ms - broker matching "
                                 "slow (consider another broker)");
                    }
                }

                // --- Online Learning Feedback Integration ---
                // Capture the ML entry (score + REAL feature vector) ONLY on an
                // ENTRY fill. A close fill reports the SAME position_id on MT5
                // (DEAL_POSITION_ID) and is bound to this engine, so without
                // this gate it would overwrite the stored entry vector with
                // exit-time features before the update below reads it. The
                // entry/exit label is fixed at send time (order_type), never a
                // report-time guess.
                const bool ml_entry_fill =
                    std::strcmp(otype_label, "buy-open") == 0 ||
                    std::strcmp(otype_label, "sell-open") == 0;
                if (ml_entry_fill &&
                    (std::strcmp(rep->status, "FILLED") == 0 ||
                     std::strcmp(rep->status, "PARTIAL_FILL") == 0)) {
                    if (rep->position_id == 0) {
                        // ML-05: some venues (e.g. cFIX tag 721) may report an
                        // entry fill with no position id. Without one the entry
                        // cannot be keyed and the close cannot match it, so ML
                        // learning would silently never happen. Fail visible
                        // once per engine instead of going quiet.
                        const auto ow = order_owner_.find(rep->client_order_id);
                        if (ow != order_owner_.end() && ow->second &&
                            ow->second->stg_type == "ml_alpha" &&
                            !ow->second->ml_no_posid_warned) {
                            ow->second->ml_no_posid_warned = true;
                            std::printf(
                                "ML    WARN [%s] ml_alpha entry fill has no "
                                "position_id; online learning disabled for this "
                                "venue (key the entry by client_order_id to "
                                "enable)\n", ow->second->name.c_str());
                        }
                    } else {
                        const auto it = order_owner_.find(rep->client_order_id);
                        if (it != order_owner_.end()) {
                            SymbolEngine* owner_eng = it->second;
                            if (owner_eng && owner_eng->stg_type == "ml_alpha") {
                                MlAlphaStrategy* ml_stg =
                                    dynamic_cast<MlAlphaStrategy*>(
                                        owner_eng->strat.get());
                                if (ml_stg) {
                                    // M3: prefer the SIGNAL-TIME snapshot taken
                                    // at dispatch (keyed by client_order_id);
                                    // fall back to the current features only if
                                    // none was stashed.
                                    MlEntry e;
                                    const auto pit = ml_pending_signal.find(
                                        rep->client_order_id);
                                    if (pit != ml_pending_signal.end()) {
                                        e = std::move(pit->second);
                                        ml_pending_signal.erase(pit);
                                    } else if (!ml_stg->features().empty()) {
                                        e.score = ml_stg->last_score();
                                        e.features = ml_stg->features();
                                    }
                                    if (!e.features.empty()) {
                                        ml_entries[rep->position_id] =
                                            std::move(e);
                                        std::printf(
                                            "ML    captured entry pos=%llu "
                                            "score=%.4f features=%zu\n",
                                            static_cast<unsigned long long>(
                                                rep->position_id),
                                            ml_stg->last_score(),
                                            ml_entries[rep->position_id]
                                                .features.size());
                                    }
                                }
                            }
                        }
                    }
                }

                // Detect position close and trigger online update
                if (!eng->keeper.open() && was_open && rep->position_id) {
                    // Position just closed - calculate PnL delta and update learner
                    const double entry_pnl = pre_realized;
                    const double close_pnl = eng->keeper.realized_pnl();
                    const double pnl_delta = close_pnl - entry_pnl;

                    std::printf("ML    position closed: pnl_delta=$%.2f\n", pnl_delta);
                    trade_returns.push_back(pnl_delta);
                    if (trade_returns.size() > 512) trade_returns.erase(trade_returns.begin());
                metrics_snap.var99_cents.store(
                    static_cast<std::int64_t>(std::llround(hft::historical_var99(trade_returns) * 100.0)),
                    std::memory_order_relaxed);

                    // Update engine PnL history for auto-promoter
                    engine_pnl_history[eng->name] = close_pnl;
                    engine_win_rate[eng->name] = (pnl_delta > 0) ? 1.0 : 0.0;

                    // Update the ML model from the entry that opened THIS
                    // position (exact match by position_id), using the real
                    // feature vector captured at entry. When M1 gap-convergence
                    // labelling is active it already trained the model from gap
                    // outcomes above, so the PnL label here is skipped to avoid
                    // two conflicting signals; it remains the fallback when M1
                    // is disabled (ml_gap_horizon_ticks=0).
                    {
                        const auto mit = ml_entries.find(rep->position_id);
                        if (mit != ml_entries.end()) {
                            if (auto* ml_stg = dynamic_cast<MlAlphaStrategy*>(
                                    eng->strat.get())) {
                                if (!ml_stg->gap_label_enabled()) {
                                    // Label: +1 win / -1 loss (PnL fallback).
                                    const double label =
                                        pnl_delta > 0.0 ? 1.0 : -1.0;
                                    // Count only updates that actually applied
                                    // a step (no-op on empty model/features).
                                    if (ml_stg->update_with_label(
                                            mit->second.features, label)) {
                                        metrics_snap.ml_online_updates_total
                                            .fetch_add(1,
                                                       std::memory_order_relaxed);
                                    }
                                }
                            }
                            ml_entries.erase(mit);
                        }
                    }

                    // Feed engine PnL to auto-promoter for A/B testing
                    AutoPromoter::PromotionResult promo = auto_promoter.step(
                        eng->symbol, engine_pnl_history, engine_win_rate);

                    if (promo.promoted) {
                        std::printf("ML    PROMOTION: %s -> %s (win_rate=%.2f)\n",
                                    promo.winner.c_str(), promo.loser.c_str(), promo.win_rate);
                        // Update ML auto-promotion metric
                        metrics_snap.ml_auto_promotions_total.fetch_add(1, std::memory_order_relaxed);
                    }

                    // Periodic checkpoint — ML engines only; other engine
                    // types (twoleg etc.) have no model to save
                    if (auto* ml_stg =
                            dynamic_cast<MlAlphaStrategy*>(eng->strat.get())) {
                        if (checkpoint_mgr.maybe_checkpoint(ml_stg->model(),
                                                            eng->symbol)) {
                            std::printf("ML    checkpoint saved for %s\n",
                                        eng->symbol.c_str());
                            // Update ML checkpoint save metric
                            metrics_snap.ml_checkpoint_saves_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                }

                // Consume pending ML updates and apply to strategy models
                // (removed in M0: online updates are applied directly to each
                // ML strategy via update_with_label with the real features.)

                // Hedge pair resolution (parallel ORDER_INTENT): each terminal
                // report updates the pair it belongs to. An ORPHAN — one leg
                // filled while its sibling was rejected — triggers the
                // anti-unhedged revert: the filled leg is closed immediately.
                // Both filled = hedge locked (entry gap frozen for the
                // combined exit). Both rejected = clean discard.
                {
                    auto pit = std::find_if(
                        hedge_pairs.begin(), hedge_pairs.end(),
                        [&](const HedgePair& hp) {
                            return hp.primary_id == rep->client_order_id ||
                                   hp.mirror_id == rep->client_order_id;
                        });
                    if (pit != hedge_pairs.end()) {
                        const bool is_prim =
                            pit->primary_id == rep->client_order_id;
                        const bool rejected =
                            std::strcmp(rep->status, "REJECTED") == 0 ||
                            std::strcmp(rep->status, "CANCELLED") == 0;
                        const bool filled =
                            (std::strcmp(rep->status, "FILLED") == 0 ||
                             std::strcmp(rep->status, "PARTIAL_FILL") == 0) &&
                            rep->position_id != 0;
                        if (is_prim) {
                            pit->prim_done   = filled || rejected;
                            pit->prim_filled = filled;
                            if (filled) pit->prim_ticket = rep->position_id;
                        } else {
                            pit->mir_done    = filled || rejected;
                            pit->mir_filled  = filled;
                            if (filled) pit->mir_ticket = rep->position_id;
                        }
                        if (pit->prim_done && pit->mir_done) {
                            if (pit->prim_filled != pit->mir_filled) {
                                SymbolEngine* orphan = pit->prim_filled
                                                           ? pit->prim_eng
                                                           : pit->mir_eng;
                                std::printf("REVERT  orphan pair id=%llu/%llu — closing unhedged leg\n",
                                            static_cast<unsigned long long>(pit->primary_id),
                                            static_cast<unsigned long long>(pit->mirror_id));
                                            ui_audit(hft::UiAudit_Revert, eng->symbol, "orphan detected - unhedged leg closed");
                                if (orphan != nullptr && !orphan->open_pos.empty())
                                    close_one_ticket(
                                        orphan, orphan->open_pos.back().first,
                                        orphan->open_pos.back().second,
                                        "orphan revert");
                            } else if (pit->prim_filled) {
                                // hedge locked: freeze the entry gap on BOTH
                                // strategy instances for the combined exit
                                int pair_kind = 0;
                                const Px entry_gap = pit->entry_gap;
                                if (auto* oh = dynamic_cast<
                                        OneLegHiddenStrategy*>(
                                        pit->prim_eng->strat.get())) {
                                    // S15: primary + hedge filled together;
                                    // the hedge leg is released on its timer.
                                    pair_kind = 2;
                                    oh->begin_pair(entry_gap);
                                    pit->prim_eng->hidden_primary = true;
                                    pit->prim_eng->hidden_hedge = false;
                                    pit->prim_eng->hidden_released = false;
                                    if (pit->mir_eng != nullptr) {
                                        pit->mir_eng->hidden_hedge = true;
                                        pit->mir_eng->hidden_primary = false;
                                        pit->mir_eng->hidden_released = false;
                                        const auto hp_it = hidden_plans.find(
                                            pit->prim_eng->symbol);
                                        const Nanos delay =
                                            hp_it != hidden_plans.end()
                                                ? hp_it->second.release_ns
                                                : 1000000000LL;
                                        pit->mir_eng->hidden_release_ns =
                                            now_ns() + delay;
                                    }
                                } else if (auto* ml = dynamic_cast<
                                        MultiLegSpreadStrategy*>(
                                        pit->prim_eng->strat.get())) {
                                    // S14: the journal keeps the semantic
                                    // long leg in venue_a (pair_kind 0).
                                    pair_kind = 0;
                                    if (pit->mir_eng != nullptr)
                                        ml->begin_pair_venues(
                                            entry_gap,
                                            pit->prim_eng->trade_venue,
                                            pit->mir_eng->trade_venue);
                                } else if (auto* tl = dynamic_cast<
                                               TwoLegSpreadStrategy*>(
                                               pit->prim_eng->strat.get())) {
                                    pair_kind = tl->pair_kind();
                                    // S13 slots: key the slot by the pair's
                                    // primary order id so N slots can be
                                    // live and exit independently.
                                    tl->begin_pair(pit->primary_id,
                                                   pair_kind, entry_gap);
                                    if (pit->mir_eng != nullptr)
                                        if (auto* tl2 = dynamic_cast<
                                                TwoLegSpreadStrategy*>(
                                                pit->mir_eng->strat.get()))
                                            tl2->begin_pair(pit->primary_id,
                                                            pair_kind,
                                                            entry_gap);
                                }
                                pit->prim_eng->pair_id = pit->primary_id;
                                pit->prim_eng->pair_locked = true;
                                pit->prim_eng->pair_partner = pit->mir_eng;
                                if (pit->mir_eng != nullptr) {
                                    pit->mir_eng->pair_id = pit->primary_id;
                                    pit->mir_eng->pair_locked = true;
                                    pit->mir_eng->pair_partner = pit->prim_eng;
                                }
                                if (pit->mir_eng != nullptr &&
                                    pit->prim_ticket != 0 &&
                                    pit->mir_ticket != 0)
                                    journal.append_pair(
                                        {pit->primary_id, pit->prim_ticket,
                                         pit->prim_eng->trade_venue,
                                         pit->mir_ticket, pit->mir_eng->trade_venue,
                                         entry_gap, pair_kind, now_ns()});
                                std::printf("PAIR   locked id=%llu/%llu\n",
                                            static_cast<unsigned long long>(pit->primary_id),
                                            static_cast<unsigned long long>(pit->mirror_id));
                                ui_audit(hft::UiAudit_Pair, eng->symbol,
                                         "hedge locked (both legs filled)");
                            } else {
                                std::printf("PAIR   both rejected id=%llu/%llu — clean\n",
                                            static_cast<unsigned long long>(pit->primary_id),
                                            static_cast<unsigned long long>(pit->mirror_id));
                            }
                            hedge_pairs.erase(pit);
                        }
                    }
                }

                // per-ticket position book maintenance (hedging accounts):
                // a fill whose position ticket is in closing_tickets = a
                // confirmed close (drop the ticket); otherwise it is an
                // entry position (new or volume update)
                if (rep->position_id != 0) {
                    auto& op  = eng->open_pos;
                    auto& cl  = eng->closing_tickets;
                    auto cit  = std::find(cl.begin(), cl.end(), rep->position_id);
                    auto it   = std::find_if(op.begin(), op.end(),
                        [&](const auto& p) { return p.first == rep->position_id; });
                    const bool is_fill =
                        std::strcmp(rep->status, "FILLED") == 0 ||
                        std::strcmp(rep->status, "PARTIAL_FILL") == 0;
                    if (cit != cl.end()) {
                        const bool close_failed =
                            std::strcmp(rep->status, "REJECTED") == 0 ||
                            std::strcmp(rep->status, "CANCELLED") == 0;
                        const bool close_fill =
                            std::strcmp(rep->status, "FILLED") == 0 ||
                            std::strcmp(rep->status, "PARTIAL_FILL") == 0;
                        if (close_failed) {
                            cl.erase(cit);
                            close_orders.erase(rep->client_order_id);
                            if (rep->position_qty == -2) {
                                // MT4 sentinel: the ticket no longer exists.
                                // Drop it instead of resending close for a
                                // position that was already netted off.
                                if (it != op.end()) op.erase(it);
                                ml_entries.erase(rep->position_id); // ML-10
                                journal.append_close(eng->symbol,
                                                     rep->position_id,
                                                     now_ns());
                                const auto pv = ticket_venue.find(
                                    rep->position_id);
                                if (pv != ticket_venue.end())
                                    protections.erase(
                                        {pv->second, rep->position_id});
                                protections.erase(
                                    {eng->trade_venue,
                                     rep->position_id});
                                ticket_venue.erase(rep->position_id);
                                eng->close_retry_ns = 0;
                                std::printf(
                                    "CLOSE GONE [%s] pos=%llu %s - ticket "
                                    "removed from book\n",
                                    eng->name.c_str(),
                                    static_cast<unsigned long long>(
                                        rep->position_id),
                                    rep->status);
                                ui_audit(hft::UiAudit_Revert, eng->name,
                                         "close rejected - ticket gone");
                            } else {
                                // Broker kept the position (async reject or
                                // cancel): keep the ticket and retry.
                                eng->close_retry_ns =
                                    now_ns() + 1000000000LL;
                                std::printf(
                                    "CLOSE FAIL [%s] pos=%llu %s - position "
                                    "kept\n",
                                    eng->name.c_str(),
                                    static_cast<unsigned long long>(
                                        rep->position_id),
                                    rep->status);
                                ui_audit(hft::UiAudit_Revert, eng->name,
                                         "close rejected - position kept");
                            }
                        } else if (close_fill) {
                            // Book the broker's remaining volume when the EA
                            // sent it; otherwise fall back to deal-volume
                            // accounting for older EA binaries.
                            if (rep->position_qty >= 0) {
                                if (rep->position_qty == 0) {
                                    if (it != op.end()) {
                                        op.erase(it);
                                        it = op.end();
                                    }
                                } else if (it != op.end()) {
                                    it->second = rep->position_qty;
                                }
                            } else if (it != op.end()) {
                                Lots done = rep->filled_qty;
                                if (done <= 0) done = it->second;
                                if (done >= it->second) {
                                    op.erase(it);
                                    it = op.end();
                                } else {
                                    it->second -= done;
                                }
                            }
                            const auto close_it =
                                close_orders.find(rep->client_order_id);
                            const bool has_close_ref =
                                close_it != close_orders.end();
                            const CloseOrderRef fill_ref =
                                has_close_ref ? close_it->second
                                              : CloseOrderRef{};
                            close_orders.erase(rep->client_order_id);
                            if (has_close_ref &&
                                std::strcmp(rep->status, "FILLED") == 0)
                                publish_trade_row(
                                    eng, fill_ref, *rep,
                                    eng->keeper.realized_pnl() -
                                        pre_realized);
                            const bool flat = it == op.end();
                            if (flat) {
                                cl.erase(cit);
                                journal.append_close(eng->symbol,
                                                     rep->position_id,
                                                     now_ns());
                                const auto pv = ticket_venue.find(
                                    rep->position_id);
                                if (pv != ticket_venue.end())
                                    protections.erase(
                                        {pv->second, rep->position_id});
                                protections.erase(
                                    {eng->trade_venue,
                                     rep->position_id});
                                ticket_venue.erase(rep->position_id);
                            } else if (std::strcmp(rep->status,
                                                   "FILLED") == 0) {
                                // Order is done but the broker position still
                                // has volume: drop the marker so the next exit
                                // pass can send the remainder.
                                cl.erase(cit);
                            }
                        }
                    } else if (it != op.end()) {
                        if (is_fill && rep->position_qty > 0)
                            it->second = rep->position_qty;
                        else if (is_fill && rep->position_qty < 0 &&
                                 rep->filled_qty > 0)
                            it->second += rep->filled_qty;
                        else if (std::strcmp(rep->status, "REJECTED") == 0 ||
                                 std::strcmp(rep->status, "CANCELLED") == 0) {
                            // Fill-proof invariant: a rejected/cancelled entry
                            // must never leave the ticket in the open book
                            // (UI "open" can only agree with the broker if the
                            // book is built from fills alone).
                            op.erase(it);
                            ticket_venue.erase(rep->position_id);
                        }
                    } else if (is_fill &&
                               (rep->position_qty > 0 ||
                                (rep->position_qty < 0 &&
                                 rep->filled_qty > 0))) {
                        op.emplace_back(
                            rep->position_id,
                            rep->position_qty >= 0
                                ? rep->position_qty
                                : rep->filled_qty);
                        // S10: measure this entry fill against the signal
                        // reference (market orders with no reference fall
                        // back to the venue best quote in send_tracked).
                        eng->entry_slip_pts = 0;
                        eng->entry_edge_pts = 0;
                        eng->signal_px = report_ref_px; // A3 anchor (0 if none)
                        if (report_ref_px > 0 && rep->avg_price > 0) {
                            const double adverse =
                                osd == Side::Buy
                                    ? static_cast<double>(rep->avg_price -
                                                          report_ref_px)
                                    : static_cast<double>(report_ref_px -
                                                          rep->avg_price);
                            const double adverse_norm =
                                adverse * eng->price_multiplier;
                            eng->entry_slip_pts =
                                adverse_norm > 0.0
                                    ? static_cast<std::int64_t>(
                                          std::llround(adverse_norm / eng->point_px))
                                    : 0;
                            eng->entry_edge_pts =
                                report_edge_pts > 0.0
                                    ? static_cast<std::int64_t>(std::llround(
                                          report_edge_pts))
                                    : static_cast<std::int64_t>(std::llround(
                                          cfg.min_gap_points));
                        }
                        journal.append_open(eng->symbol, rep->position_id,
                                            eng->keeper.side(), rep->filled_qty,
                                            rep->avg_price, now_ns(),
                                            eng->signal_px);
                        if (eng->smart_close_adjust_tpsl &&
                            eng->stg_type != "twoleg" &&
                            eng->stg_type != "hidden")
                            eng->exit_slip_pts = eng->entry_slip_pts;
                        if (eng->broker_tp_sl_enabled &&
                            eng->stg_type != "twoleg" && eng->stg_type != "hidden" &&
                            rep->avg_price > 0) {
                            const Px tp_off = static_cast<Px>(
                                std::llround(static_cast<double>(eng->tp_points) +
                                            eng->broker_tp_pad_points)) *
                                eng->point_px;
                            const Px sl_off = static_cast<Px>(
                                std::llround(static_cast<double>(eng->sl_points) +
                                            eng->broker_sl_pad_points)) *
                                eng->point_px;
                            ProtectState ps{};
                            ps.eng      = eng;
                            ps.ticket   = rep->position_id;
                            ps.side     = osd;
                            ps.entry_px = rep->avg_price;
                            ps.tp_px    = tp_off > 0
                                ? (osd == Side::Buy
                                       ? rep->avg_price + tp_off
                                       : rep->avg_price - tp_off)
                                : 0;
                            ps.sl_px    = sl_off > 0
                                ? (osd == Side::Buy
                                       ? rep->avg_price - sl_off
                                       : rep->avg_price + sl_off)
                                : 0;
                            ps.best_px  = rep->avg_price;
                            if (ps.tp_px <= 0) ps.tp_px = 0;
                            if (ps.sl_px <= 0) ps.sl_px = 0;
                            if ((ps.sl_px > 0 || ps.tp_px > 0) &&
                                venue->protect_position(
                                    eng->trade_venue, ps.ticket,
                                    ps.sl_px, ps.tp_px)) {
                                ps.last_send = now_ns();
                                protections[{eng->trade_venue,
                                             ps.ticket}] = ps;
                                std::printf(
                                    "PROTECT [%s] t=%llu sl=%s tp=%s\n",
                                    eng->name.c_str(),
                                    static_cast<unsigned long long>(ps.ticket),
                                    px_to_string(ps.sl_px).c_str(),
                                    px_to_string(ps.tp_px).c_str());
                            } else {
                                std::printf(
                                    "PROTECT [%s] t=%llu unsupported/failed\n",
                                    eng->name.c_str(),
                                    static_cast<unsigned long long>(
                                        rep->position_id));
                            }
                        }
                        const Nanos filled_at = now_ns();
                        eng->entry_filled_ns = filled_at;
                        eng->entry_latency_ms =
                            rep->latency_ns > 0
                                ? static_cast<double>(rep->latency_ns) /
                                      1e6
                                : 0.0;
                        // Phase 0: MinOrderTime + Randomized Closure deadline.
                        const std::int64_t hold_ms =
                            hft::sample_hold_delay_ms(eng->hold_policy, eng->rng);
                        eng->close_allowed_ns =
                            filled_at +
                            static_cast<Nanos>(hold_ms) * 1000000LL;
                        if (hold_ms > 0)
                            std::printf("HOLD  [%s] close allowed in %lldms "
                                        "(min=%lld jitter=%lld..%lld)\n",
                                        eng->name.c_str(),
                                        static_cast<long long>(hold_ms),
                                        static_cast<long long>(eng->hold_policy.min_hold_ms),
                                        static_cast<long long>(eng->hold_policy.jitter_from_ms),
                                        static_cast<long long>(eng->hold_policy.jitter_to_ms));
                    }
                }
                // S10 Smart Close: a fill that consumed the configured share
                // of the signal edge is not left waiting for TP/SL. A pair is
                // judged on both legs' total adverse slippage.
                if (eng->smart_close_enabled && eng->stg_type != "hidden" &&
                    !eng->smart_close_fired &&
                    !eng->open_pos.empty() && eng->entry_edge_pts > 0) {
                    SymbolEngine* smart_twin = nullptr;
                    if (eng->stg_type == "twoleg") {
                        smart_twin = twin_engine(eng);
                        if (smart_twin == nullptr ||
                            !smart_twin->pair_locked ||
                            smart_twin->open_pos.empty())
                            smart_twin = nullptr;
                    }

                    hft::SmartCloseInput sc_in{};
                    sc_in.enabled        = eng->smart_close_enabled;
                    sc_in.hidden         = eng->stg_type == "hidden";
                    sc_in.fired          = eng->smart_close_fired;
                    sc_in.has_position   = !eng->open_pos.empty();
                    sc_in.twoleg         = eng->stg_type == "twoleg";
                    sc_in.pair_ready     = smart_twin != nullptr;
                    sc_in.slippage_pct   = eng->smart_close_slippage_pct;
                    sc_in.edge_pts       = eng->entry_edge_pts;
                    sc_in.slip_pts       = eng->entry_slip_pts;
                    if (smart_twin != nullptr) {
                        sc_in.twin_edge_pts = smart_twin->entry_edge_pts;
                        sc_in.twin_slip_pts = smart_twin->entry_slip_pts;
                    }

                    const hft::SmartCloseDecision sc =
                        hft::decide_smart_close(sc_in,
                            eng->smart_close_adjust_tpsl);
                    if (sc.fire) {
                        eng->exit_slip_pts = sc.exit_slip_pts;
                        eng->smart_close_fired = true;
                        if (smart_twin != nullptr) {
                            smart_twin->exit_slip_pts = sc.exit_slip_pts;
                            smart_twin->smart_close_fired = true;
                            std::printf(
                                "SMART close [%s+%s] slip=%lldpt "
                                "edge=%lldpt (%.0f%%) - pair flat\n",
                                eng->name.c_str(),
                                smart_twin->name.c_str(),
                                static_cast<long long>(sc.slip_pts),
                                static_cast<long long>(sc.edge_pts),
                                eng->smart_close_slippage_pct);
                            close_all_positions(smart_twin,
                                                "smart close");
                        } else {
                            std::printf(
                                "SMART close [%s] slip=%lldpt "
                                "edge=%lldpt (%.0f%%)\n",
                                eng->name.c_str(),
                                static_cast<long long>(sc.slip_pts),
                                static_cast<long long>(sc.edge_pts),
                                eng->smart_close_slippage_pct);
                        }
                        ui_audit(hft::UiAudit_Close, eng->name,
                                 "SMART CLOSE - entry slippage ate the edge");
                        close_all_positions(eng, "smart close");
                    }
                }
                if (eng->open_pos.empty()) {
                    // all pair legs closed: re-arm the strategy's entry detection
                    SymbolEngine* hidden_partner = eng->pair_partner;
                    // Classic TwoLeg / S14: journal the pair close only after
                    // the LAST leg is broker-confirmed flat.
                    if (!eng->hidden_mode && eng->pair_id != 0 &&
                        (hidden_partner == nullptr ||
                         hidden_partner->open_pos.empty())) {
                        journal.append_pair_close(eng->pair_id, now_ns());
                        if (hidden_partner != nullptr)
                            hidden_partner->pair_id = 0;
                        eng->pair_id = 0;
                    }
                    const std::uint64_t closed_pair_id = eng->pair_id;
                    eng->close_allowed_ns = 0;
                    eng->pair_armed = false;
                    eng->pair_locked = false;
                    eng->pair_partner = nullptr;
                    eng->entry_slip_pts = 0;
                    eng->entry_edge_pts = 0;
                    eng->exit_slip_pts = 0;
                    eng->smart_close_fired = false;
                    if (eng->hidden_hedge) {
                        const bool already_released = eng->hidden_released;
                        // Hedge flat is broker-confirmed: the hidden pair is
                        // no longer a hedge unit, journal it exactly once.
                        if (eng->pair_id != 0) {
                            journal.append_pair_close(eng->pair_id, now_ns());
                            if (hidden_partner != nullptr)
                                hidden_partner->pair_id = 0;
                            eng->pair_id = 0;
                        }
                        if (!already_released && hidden_partner != nullptr) {
                            // Hedge died before the release timer: keep the
                            // surviving primary as a normal tpsl one-leg.
                            hidden_partner->exit_mode = "tpsl";
                            hidden_partner->pair_locked = false;
                            hidden_partner->pair_id = 0;
                            hidden_partner->pair_partner = nullptr;
                            hidden_partner->hidden_primary = false;
                            hidden_partner->hidden_hedge = false;
                            // Solo survivor: released=true is what lets the
                            // exit path manage it. released=false here
                            // would hold the primary forever.
                            hidden_partner->hidden_released = true;
                            hidden_partner->hidden_release_ns = 0;
                        }
                        eng->hidden_hedge = false;
                        eng->hidden_released = false;
                        eng->hidden_release_ns = 0;
                        if (!already_released) {
                            if (auto* oh = dynamic_cast<
                                    OneLegHiddenStrategy*>(
                                    eng->strat.get()))
                                oh->end_pair();
                        } else if (hidden_partner != nullptr) {
                            // Broker confirmed the released hedge flat; now
                            // the primary may run as a normal tpsl one-leg.
                            hidden_partner->hidden_released = true;
                            hidden_partner->pair_locked = false;
                            hidden_partner->pair_id = 0;
                            hidden_partner->exit_mode = "tpsl";
                            hidden_partner->pair_partner = nullptr;
                        }
                    } else if (eng->hidden_primary) {
                        if (!eng->hidden_released && hidden_partner != nullptr &&
                            !hidden_partner->open_pos.empty() &&
                            hidden_partner->closing_tickets.empty() &&
                            !hidden_partner->keeper.busy(now_ns()))
                            close_all_positions(
                                hidden_partner,
                                "hidden primary flat before release");
                        if (hidden_partner != nullptr) {
                            hidden_partner->pair_locked = false;
                            hidden_partner->pair_id = 0;
                            hidden_partner->pair_partner = nullptr;
                            hidden_partner->hidden_primary = false;
                            hidden_partner->hidden_hedge = false;
                            hidden_partner->hidden_released = false;
                            hidden_partner->hidden_release_ns = 0;
                        }
                        eng->hidden_primary = false;
                        eng->hidden_released = false;
                        eng->hidden_release_ns = 0;
                        if (auto* oh = dynamic_cast<OneLegHiddenStrategy*>(
                                eng->strat.get()))
                            oh->end_pair();
                    } else if (eng->stg_type == "twoleg" && eng->multi_leg) {
                        if (auto* ml = dynamic_cast<MultiLegSpreadStrategy*>(
                                eng->strat.get()))
                            ml->end_pair();
                    } else if (eng->stg_type == "twoleg") {
                        if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                                eng->strat.get()))
                            tl->end_pair(closed_pair_id);
                    }
                }
                metrics_snap.fills.fetch_add(1, std::memory_order_relaxed);
                metrics_snap.sym_net_lots[eng->slot].store(
                    eng->keeper.net_lots(), std::memory_order_relaxed);
                metrics_snap.sym_realized_cents[eng->slot].store(
                    static_cast<std::int64_t>(eng->keeper.realized_pnl() * 100),
                    std::memory_order_relaxed);
                if (std::strcmp(rep->status, "FILLED") == 0 ||
                    std::strcmp(rep->status, "PARTIAL_FILL") == 0)
                    metrics_snap.sym_fills[eng->slot].fetch_add(1, std::memory_order_relaxed);
                if (std::strcmp(rep->status, "REJECTED") == 0)
                    metrics_snap.sym_rejects[eng->slot].fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (!buffer.pop(tick)) {
            if (stop.load(std::memory_order_relaxed)) break;
            if (cfg.max_runtime_sec > 0 &&
                std::chrono::steady_clock::now() - t_start >=
                    std::chrono::seconds(cfg.max_runtime_sec)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            continue;
        }
        ++ticks_popped;
        if (trace) trace->on_tick(tick);
        if (tick_writer) tick_writer->write(tick);
        vol_filters[tick.symbol].on_mid((tick.bid + tick.ask) / 2);
        venue_quotes[tick.venue_id] = hft::VenueQuote(tick.venue_id, tick.bid,
                                                       tick.ask, tick.receive_ts_ns, true);
        // S7 Session Control: session equity is InitialBalancePt plus closed
        // and floating result, all in price points. Update the trailing peak
        // on every accepted tick; a breach latches the entry gate until the
        // engine is restarted. Exits below are never gated by this.
        bool any_session_blocked = false;
        for (auto& [sess_symbol, sess] : session_controls) {
            if (!sess.enabled()) continue;
            double closed_pts = 0.0;
            double floating_pts = 0.0;
            SymbolEngine* rep = nullptr;
            for (const auto& e : engines) {
                if (e->symbol != sess_symbol) continue;
                if (rep == nullptr) rep = e.get();
                closed_pts += e->keeper.realized_points();
                Px mark = e->last_trade_px;
                const auto qit = venue_quotes.find(e->trade_venue);
                if (qit != venue_quotes.end()) {
                    const hft::VenueQuote& q = qit->second;
                    if (e->keeper.net_lots() > 0 && q.bid > 0)
                        mark = q.bid;
                    else if (e->keeper.net_lots() < 0 && q.ask > 0)
                        mark = q.ask;
                }
                floating_pts += e->keeper.unrealized_points(mark);
            }
            if (rep == nullptr) continue;
            const double equity_pt =
                sess.initial_balance_pt() + closed_pts + floating_pts;
            if (sess.update(equity_pt)) {
                metrics_snap.session_dd_trips.fetch_add(
                    1, std::memory_order_relaxed);
                std::printf(
                    "SESSION [%s] drawdown reached equity=%.1fpt peak=%.1fpt "
                    "limit=%.1fpt - NEW entries blocked until restart\n",
                    sess_symbol.c_str(), equity_pt, sess.peak_pt(),
                    sess.threshold_pt());
                ui_audit(hft::UiAudit_Reject, rep->name,
                         "SessionControl max drawdown - entries blocked");
            }
            if (sess.blocked()) any_session_blocked = true;
        }
        metrics_snap.session_dd_blocked.store(any_session_blocked ? 1 : 0,
                                              std::memory_order_relaxed);

        {
            static Nanos last_risk = 0;
            const Nanos rn = now_ns();
            if (rn - last_risk >= 500000000LL) {
                last_risk = rn;
                double eq = 0.0, unrealized = 0.0;
                for (const auto& e : engines) {
                    eq += e->keeper.realized_pnl();
                    unrealized += e->keeper.unrealized_pnl(e->last_trade_px);
                }
                dd_guard.update(eq + unrealized);
                const bool clock_bad =
                    cfg.max_clock_offset_ms > 0.0 &&
                    clock_guard.breached(cfg.max_clock_offset_ms);
                metrics_snap.clock_offset_us.store(
                    static_cast<std::int64_t>(
                        std::llround(clock_guard.median_offset_ms() * 1000.0)),
                    std::memory_order_relaxed);
                metrics_snap.clock_breached.store(clock_bad ? 1 : 0,
                                                 std::memory_order_relaxed);
                metrics_snap.fix_gaps.store(
                    hft::FixMarketDataSession::total_gaps(),
                    std::memory_order_relaxed);
                metrics_snap.fix_gap_resyncs.store(
                    hft::FixMarketDataSession::total_gap_resyncs(),
                    std::memory_order_relaxed);
                if (fanout != nullptr)
                    metrics_snap.fanout_orphans.store(
                        fanout->follower_orphans(), std::memory_order_relaxed);
                static Nanos last_venue_save = 0;
                if (rn - last_venue_save >= 60000000000LL) {
                    last_venue_save = rn;
                    hft::save_venue_stats(cfg.venue_stats_path, venue_stats);
                }
                if (clock_bad) {
                    static Nanos last_clock_warn = 0;
                    if (rn - last_clock_warn > 60000000000LL) {
                        last_clock_warn = rn;
                        std::printf("CLOCK  offset-ms=%.1f limit=%.1f | ", clock_guard.median_offset_ms(), cfg.max_clock_offset_ms);
                    }
                }
                if (clock_bad != clock_alert_logged) {
                    clock_alert_logged = clock_bad;
                    if (clock_bad) {
                        hft::ComplianceEvent ce{};
                        ce.ts_ns = rn;
                        ce.kind = 4;
                        ce.engine = "CLOCK";
                        ce.status = "CLOCK_DRIFT";
                        ce.latency_ns = static_cast<Nanos>(
                            clock_guard.median_offset_ms() * 1000000.0);
                        clog.append(ce);
                    }
                }
                metrics_snap.unrealized_cents.store(
                    static_cast<std::int64_t>(std::llround(unrealized * 100.0)),
                    std::memory_order_relaxed);
            }
        }
        metrics_snap.ticks_popped.store(ticks_popped, std::memory_order_relaxed);
        metrics_snap.ticks_pushed.store(buffer.pushed(), std::memory_order_relaxed);

        last_tick_ns[tick.venue_id] = now_ns();
        venue_tps[tick.venue_id].on_tick(last_tick_ns[tick.venue_id]);
        if (tick.exchange_ts_ns != 0) {
            clock_guard.sample(tick.exchange_ts_ns, tick.receive_ts_ns);
            const Nanos age = tick.receive_ts_ns - tick.exchange_ts_ns;
            if (age > 0) {
                lat_sum += age;
                ++lat_n;
                if (age > lat_max) lat_max = age;
                metrics_snap.latency_sum_ns.store(lat_sum, std::memory_order_relaxed);
                metrics_snap.latency_max_ns.store(lat_max, std::memory_order_relaxed);
                metrics_snap.latency_n.store(lat_n, std::memory_order_relaxed);
            }
        }

        // S2: feed the quote-state handle before evaluating the Start gate or
        // routing the tick to a strategy. Unknown venues stay ignored.
        provider_registry.observe(tick);

        // startup readiness (per tick): both feeders + executors connected,
        // then a short cooldown before the first entry
        const bool sys_conn = system_ready();
        if (sys_conn && ready_since == 0) {
            ready_since = now_ns();
            std::printf("SYSTEM  ready — cooldown %ds before entries\n",
                        cfg.startup_cooldown_sec);
        }
        if (!sys_conn) ready_since = 0;
        const bool clock_ok =
            cfg.max_clock_offset_ms <= 0.0 ||
            !clock_guard.breached(cfg.max_clock_offset_ms);
        const bool probe_blocks_entries =
            cfg.exec_probe_enabled &&
            (!execution_probe.ready() || execution_probe.blocked());
        // S2 Start: every live provider (FAST/SIGNAL/SLOW) must have delivered
        // its first valid quote. BACKTEST providers are metadata-only. This is
        // an entry gate; recovery and emergency exits above stay independent.
        const bool providers_ready = provider_registry.all_quoted();
        const bool entries_enabled =
            sys_conn && rec_done && ready_since != 0 && clock_ok &&
            providers_ready && !probe_blocks_entries &&
            now_ns() - ready_since >=
                static_cast<Nanos>(cfg.startup_cooldown_sec) * 1000000000LL;
        if (!providers_ready && sys_conn) {
            static Nanos last_provider_gate_log = 0;
            const Nanos pn = now_ns();
            if (last_provider_gate_log == 0 ||
                pn - last_provider_gate_log > 5000000000LL) {
                last_provider_gate_log = pn;
                std::string missing;
                provider_registry.all_quoted(&missing);
                std::printf("START providers waiting: %s\n",
                            missing.empty() ? "no live provider"
                                            : missing.c_str());
            }
        }
        static bool providers_announced = false;
        if (providers_ready && !providers_announced) {
            providers_announced = true;
            std::printf("START providers ready: %zu live provider(s) "
                        "quoted\n",
                        provider_registry.live_count());
            ui_audit(hft::UiAudit_System, "providers",
                     "all live providers quoted");
        }
        if (probe_blocks_entries && sys_conn) {
            static Nanos last_probe_gate_log = 0;
            const Nanos pn = now_ns();
            if (last_probe_gate_log == 0 ||
                pn - last_probe_gate_log > 5000000000LL) {
                last_probe_gate_log = pn;
                std::printf("GUARD [exec probe] entries paused (%s)\n",
                            execution_probe.ambiguous()
                                ? "external probe ambiguous - restart"
                                : (!execution_probe.ready()
                                       ? "external probe offline"
                                       : "external provider slow"));
            }
        }
        if (sys_conn && !ready_announced && entries_enabled) {
            ready_announced = true;
            std::printf("SYSTEM  entries ENABLED\n");
        }

        // #13 algo slicing: emit due child orders (one per pass)
        if (algo_enabled && !algo_queue.empty() &&
            (!entries_enabled || entries_paused)) {
            std::printf("ALGO  cancelled %zu pending slice(s) - entries gated\n",
                        algo_queue.size());
            cancel_algo_plans("gated");
        }
        if (algo_enabled && !algo_queue.empty()) {
            const Nanos anow = now_ns();
            for (auto qit = algo_queue.begin(); qit != algo_queue.end();) {
                if (qit->next >= qit->slices.size()) {
                    ojournal.append_algo_done(qit->engine, "filled", now_ns());
                    qit = algo_queue.erase(qit);
                    continue;
                }
                const auto& sl = qit->slices[qit->next];
                if (anow - qit->start_ns <
                        static_cast<Nanos>(sl.delay_ms) * 1000000LL) {
                    ++qit;
                    continue;
                }
                SymbolEngine* aeng = nullptr;
                for (const auto& e2 : engines)
                    if (e2->name == qit->engine) aeng = e2.get();
                if (aeng == nullptr || aeng->stopped) {
                    ojournal.append_algo_done(qit->engine, "engine_gone",
                                              now_ns());
                    qit = algo_queue.erase(qit);
                    continue;
                }
                if (aeng->exec_guard.blocked() || aeng->slip_guard.blocked()) {
                    ojournal.append_algo_done(qit->engine, "guard_blocked",
                                              now_ns());
                    qit = algo_queue.erase(qit);
                    continue;
                }
                OrderRequest co{};
                co.venue_id = qit->venue;
                co.side = qit->side;
                co.qty = sl.lots;
                co.limit_price = qit->price;
                co.type = qit->type;
                co.tif = qit->type == OrderType::Market ? TimeInForce::IOC
                                                       : TimeInForce::GTC;
                co.created_ns = anow;
                std::strncpy(co.symbol, qit->symbol, sizeof(co.symbol) - 1);
                const auto cid = send_tracked(co, aeng);
                if (cid != 0) {
                    bind_order(cid, aeng);
                    order_edge[cid] = qit->edge;
                    aeng->keeper.register_order(cid, false, co.side, co.qty,
                                                co.limit_price);
                    std::printf("ALGO  child %zu/%zu [%s] %s id=%llu\n",
                                qit->next + 1, qit->slices.size(),
                                qit->engine.c_str(),
                                lots_to_string(sl.lots).c_str(),
                                (unsigned long long)cid);
                }
                ++qit->next;
                ++qit;
                break; // one child per loop pass
            }
        }

        // P0 order watchdog: REPORT deadline -> AUDIT probe
        if (rec_active) {
            for (const auto& ev : reaper.tick(now_ns())) {
                if (ev.action == hft::ReapAction::Probe) {
                    std::printf("WATCHDOG probe order=%llu %s\n",
                                (unsigned long long)ev.order_id, ev.symbol);
                    venue->request_audit(ev.symbol);
                    const auto rit = resting_orders.find(ev.order_id);
                    if (rit != resting_orders.end() && rit->second)
                        venue->cancel_order(ev.order_id);
                    continue;
                }
                auto oit = order_owner_.find(ev.order_id);
                if (oit != order_owner_.end()) {
                    std::printf("WATCHDOG no-fill order=%llu [%s]\n",
                                (unsigned long long)ev.order_id,
                                oit->second->name.c_str());
                    hft::ExecutionReport hyp{};
                    hyp.client_order_id = ev.order_id;
                    std::strcpy(hyp.status, "REJECTED");
                    hyp.done_ns = now_ns();
                    oit->second->keeper.on_report(hyp);
                    order_owner_.erase(oit);
                }
                order_ref.erase(ev.order_id);
                order_side.erase(ev.order_id);
                resting_orders.erase(ev.order_id);
                const auto cot = close_orders.find(ev.order_id);
                if (cot != close_orders.end()) {
                    SymbolEngine* co = cot->second.eng;
                    const std::uint64_t ticket = cot->second.ticket;
                    if (co != nullptr) {
                        const auto ct = std::find(co->closing_tickets.begin(),
                                                  co->closing_tickets.end(),
                                                  ticket);
                        if (ct != co->closing_tickets.end())
                            co->closing_tickets.erase(ct);
                        co->close_retry_ns = now_ns() + 1000000000LL;
                        std::printf(
                            "REVERT close no-report [%s] pos=%llu\n",
                            co->name.c_str(),
                            static_cast<unsigned long long>(ticket));
                    }
                    close_orders.erase(cot);
                }
                // a hedge leg whose REPORT was lost must still be resolved:
                // if its sibling filled, close the unhedged leg (orphan revert)
                for (auto hit = hedge_pairs.begin(); hit != hedge_pairs.end();) {
                    if (hit->primary_id == ev.order_id) hit->prim_done = true;
                    if (hit->mirror_id == ev.order_id) hit->mir_done = true;
                    if (!(hit->prim_done && hit->mir_done)) {
                        ++hit;
                        continue;
                    }
                    if (hit->prim_filled != hit->mir_filled) {
                        SymbolEngine* orphan = hit->prim_filled
                            ? hit->prim_eng : hit->mir_eng;
                        if (orphan != nullptr && !orphan->open_pos.empty()) {
                            const auto last = orphan->open_pos.back();
                            close_one_ticket(orphan, last.first, last.second,
                                             "watchdog orphan revert");
                        }
                        std::printf("REVERT orphan pair id=%llu/%llu\n",
                                    (unsigned long long)hit->primary_id,
                                    (unsigned long long)hit->mirror_id);
                    }
                    hit = hedge_pairs.erase(hit);
                }
            }
        }
            if (!rec_done && !rec_asked && system_ready()) {
                for (const auto& sym : rec_syms) venue->request_audit(sym.c_str());
                rec_asked = true;
                std::printf("RECOVERY audit requested (%zu)\n", rec_syms.size());
            }
            hft::TerminalSnapshot snap{};
            if (!rec_done && venue->take_audit(snap)) {
                const auto plan = hft::build_recovery_plan(jstart, snap, pending_pairs);
                const auto owner_for =
                    [&](const hft::TerminalTicket& tt) -> SymbolEngine* {
                    const std::uint32_t vid =
                        tt.venue_id != 0 ? tt.venue_id : snap.venue_id;
                    for (const auto& e : engines)
                        if (e->symbol == snap.symbol &&
                            (vid == 0 || e->trade_venue == vid))
                            return e.get();
                    return nullptr;
                };
                bool mapped = true;
                for (const auto& tt : plan.adopt) {
                    SymbolEngine* rx = owner_for(tt);
                    if (rx == nullptr) {
                        std::printf("RECOVERY cannot map ticket %llu venue %u\n",
                                    (unsigned long long)tt.ticket,
                                    static_cast<unsigned>(tt.venue_id));
                        mapped = false;
                        continue;
                    }
                    const Side sd = tt.type == 0 ? Side::Buy : Side::Sell;
                    rx->keeper.register_order(tt.ticket, false, sd, tt.lots, tt.price);
                    hft::ExecutionReport fl{};
                    fl.client_order_id = tt.ticket;
                    std::strcpy(fl.status, "FILLED");
                    fl.filled_qty = tt.lots;
                    fl.avg_price  = tt.price;
                    fl.done_ns    = now_ns();
                    fl.position_id = tt.ticket;
                    rx->keeper.on_report(fl);
                    rx->open_pos.emplace_back(tt.ticket, tt.lots);
                    // A3: restore the signal anchor from the journal so a
                    // TP/SL anchored on the signal survives a restart.
                    const auto jt = jstart.find(tt.ticket);
                    if (jt != jstart.end()) rx->signal_px = jt->second.signal_px;
                    metrics_snap.sym_net_lots[rx->slot].store(
                        rx->keeper.net_lots(), std::memory_order_relaxed);
                    std::printf("RECOVERY adopt %s t=%llu venue=%u\n",
                                rx->name.c_str(),
                                (unsigned long long)tt.ticket,
                                static_cast<unsigned>(rx->trade_venue));
                }
                for (const auto& pr : plan.adopt_pairs) {
                    SymbolEngine* pa = nullptr;
                    SymbolEngine* pb = nullptr;
                    for (const auto& e2 : engines) {
                        for (const auto& t2 : e2->open_pos) {
                            if (t2.first == pr.ticket_a) pa = e2.get();
                            if (t2.first == pr.ticket_b) pb = e2.get();
                        }
                    }
                    if (pa == nullptr || pb == nullptr) {
                        std::printf("RECOVERY PAIR SPLIT id=%llu t=%llu/%llu - flatten manually\n",
                                    (unsigned long long)pr.pair_id,
                                    (unsigned long long)pr.ticket_a,
                                    (unsigned long long)pr.ticket_b);
                        mapped = false;
                        continue;
                    }
                    if (auto* oh = dynamic_cast<OneLegHiddenStrategy*>(
                            pa->strat.get())) {
                        oh->begin_pair(pr.entry_gap);
                        pa->hidden_primary  = true;
                        pb->hidden_hedge    = true;
                        pa->hidden_released = false;
                        pb->hidden_released = false;
                        pa->exit_mode       = "tpsl";
                        const auto hp_it = hidden_plans.find(pa->symbol);
                        pb->hidden_release_ns =
                            now_ns() + (hp_it != hidden_plans.end()
                                           ? hp_it->second.release_ns
                                           : 1000000000LL);
                    } else if (auto* ml = dynamic_cast<
                                   MultiLegSpreadStrategy*>(
                                   pa->strat.get())) {
                        const std::uint32_t long_v =
                            pr.pair_kind == 0 ? pr.venue_a : pr.venue_b;
                        const std::uint32_t short_v =
                            pr.pair_kind == 0 ? pr.venue_b : pr.venue_a;
                        ml->begin_pair_venues(pr.entry_gap, long_v,
                                              short_v);
                    } else {
                        if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                                pa->strat.get()))
                            tl->begin_pair(pr.pair_id, pr.pair_kind,
                                           pr.entry_gap);
                        if (auto* tl2 = dynamic_cast<TwoLegSpreadStrategy*>(
                                pb->strat.get()))
                            tl2->begin_pair(pr.pair_id, pr.pair_kind,
                                            pr.entry_gap);
                    }
                    pa->pair_partner = pb;
                    pb->pair_partner = pa;
                    pa->pair_id = pr.pair_id;
                    pb->pair_id = pr.pair_id;
                    pa->pair_locked = true;
                    pb->pair_locked = true;
                    std::printf("RECOVERY pair adopt id=%llu gap=%lld kind=%d\n",
                                (unsigned long long)pr.pair_id,
                                static_cast<long long>(pr.entry_gap),
                                pr.pair_kind);
                }
                for (const auto& pr : plan.drop_pairs)
                    std::printf("RECOVERY PAIR STALE id=%llu t=%llu/%llu - not restored\n",
                                (unsigned long long)pr.pair_id,
                                (unsigned long long)pr.ticket_a,
                                (unsigned long long)pr.ticket_b);
                for (const auto& tt : plan.close_unknown) {
                    SymbolEngine* rx = owner_for(tt);
                    if (rx == nullptr) {
                        std::printf("RECOVERY cannot close unknown %llu venue %u\n",
                                    (unsigned long long)tt.ticket,
                                    static_cast<unsigned>(tt.venue_id));
                        mapped = false;
                        continue;
                    }
                    OrderRequest co{};
                    co.venue_id = tt.venue_id != 0 ? tt.venue_id : rx->trade_venue;
                    co.side = tt.type == 0 ? Side::Sell : Side::Buy;
                    co.qty = tt.lots;
                    co.limit_price = tt.price;
                    co.type = OrderType::Market;
                    co.tif = TimeInForce::IOC;
                    co.created_ns = now_ns();
                    co.position_id = tt.ticket;
                    std::strncpy(co.symbol, snap.symbol.c_str(), sizeof(co.symbol) - 1);
                    const auto cid = send_tracked(co, rx);
                    std::printf("RECOVERY close-unknown t=%llu id=%llu\n", (unsigned long long)tt.ticket, (unsigned long long)cid);
                }
                if (!mapped) {
                    std::printf("RECOVERY cannot map %s venue %u - entries stay gated | ",
                                snap.symbol.c_str(), snap.venue_id);
                } else {
                    for (const auto& r : plan.drop_stale)
                        journal.append_close(r.symbol, r.ticket, now_ns());
                    rec_done = true;
                    std::printf("RECOVERY done %s adopt=%zu unknown=%zu stale=%zu | ",
                                snap.symbol.c_str(), plan.adopt.size(),
                                plan.close_unknown.size(), plan.drop_stale.size());
                }
            }
            // R-05: S| records without a terminal R|/X| may still rest at the
            // venue after a crash. Cancel them once, before entries unlock.
            if (rec_active && rec_done && !rec_cancels_sent && system_ready()) {
                const auto pend = ojournal.pending_order_ids();
                for (const auto id : pend)
                    venue->cancel_order(id);
                if (!pend.empty())
                    std::printf("RECOVERY resting sweep: %zu pending id(s)\n",
                                pend.size());
                rec_cancels_sent = true;
            }
        if (recon_enabled && rec_done && recon_waiting) {
            hft::TerminalSnapshot bsnap{};
            if (venue->take_audit(bsnap) && bsnap.complete) {
                const Nanos rnow = now_ns();
                const Nanos interval_ns = static_cast<Nanos>(
                    cfg.emergency_reconciler_sec * 1e9);
                if (bsnap.symbol != recon_symbol ||
                    last_order_activity_ns > recon_request_ns ||
                    rnow - recon_request_ns > interval_ns * 2) {
                    // A report/order crossed this snapshot or a watchdog
                    // probe replaced it: broker truth may already be stale.
                    recon_waiting = false;
                    recon_next_ns = rnow + interval_ns;
                    std::printf("EMERGENCY discard stale audit %s\n",
                                bsnap.symbol.c_str());
                } else {
                    recon_waiting = false;
                    recon_next_ns = rnow + interval_ns;
                    if (broker_book_mismatch(bsnap, rnow))
                        emergency_flatten(bsnap, rnow);
                    else
                        std::printf("EMERGENCY book matches broker %s (%zu ticket%s)\n",
                                    bsnap.symbol.c_str(),
                                    bsnap.tickets.size(),
                                    bsnap.tickets.size() == 1 ? "" : "s");
                }
            }
        }
        const auto eng_strats = scheduler.route_all(tick);
        if (eng_strats.empty() && !route_miss_warned) {
            std::printf("route MISS symbol=%s engines=%zu\n",
                        tick.symbol, engine_by_strat.size());
            route_miss_warned = true;
        }
        for (IStrategy* strat : eng_strats) {
            SymbolEngine* eng = nullptr;
            {
                const auto it = engine_by_strat.find(strat);
                if (it != engine_by_strat.end()) eng = it->second;
            }
            if (!eng) continue;

            // A hedge pair may exit only after BOTH legs filled and the pair
            // is journaled (pair_locked set). Before that a single open leg is
            // a pending/orphaned entry, resolved by the report path — closing
            // it here would leave its later-arriving sibling naked.
            SymbolEngine* twin = twin_engine(eng);
            // S15: hold both hidden legs until the release timer fires; close
            // the hedge then, and let the primary continue as tpsl only once
            // the broker confirms that hedge leg flat.
            bool hidden_hold = false;
            if (eng->hidden_hedge) {
                hidden_hold = true;
                if (eng->hidden_release_ns != 0 &&
                    now_ns() >= eng->hidden_release_ns &&
                    !eng->open_pos.empty() && eng->closing_tickets.empty() &&
                    !eng->keeper.busy(now_ns())) {
                    if (close_all_positions(eng, "hidden hedge release")) {
                        const bool first_release = !eng->hidden_released;
                        eng->hidden_released = true;
                        // Retry in 1 s until the broker confirms the hedge
                        // flat. The primary leg must not run unhedged just
                        // because the close request was sent.
                        eng->hidden_release_ns = now_ns() + 1000000000LL;
                        if (auto* oh = dynamic_cast<
                                OneLegHiddenStrategy*>(
                                eng->strat.get()))
                            oh->release_hedge();
                        if (first_release) {
                            // close_all_positions() just journaled the pair
                            // close; the primary must not close it again.
                            if (eng->pair_partner != nullptr)
                                eng->pair_partner->pair_id = 0;
                            std::printf(
                                "HIDDEN release [%s] hedge close sent; "
                                "primary stays locked until flat\n",
                                eng->symbol.c_str());
                            ui_audit(hft::UiAudit_Close, eng->name,
                                     "OneLegHidden hedge release sent");
                        }
                    } else {
                        eng->hidden_release_ns = now_ns() + 1000000000LL;
                    }
                }
            } else if (eng->hidden_primary && !eng->hidden_released) {
                hidden_hold = true;
            } else if (eng->hidden_mode && !eng->pair_locked &&
                       !eng->hidden_released) {
                // A hidden leg that filled before its sibling must not be
                // closed by the normal exit path: the report handler either
                // locks the pair or reverts the orphan.
                hidden_hold = true;
            }
            if (!hidden_hold && !eng->open_pos.empty() &&
                eng->closing_tickets.empty() &&
                !eng->keeper.busy(now_ns()) &&
                tick.venue_id == eng->trade_venue &&
                ((twin == nullptr && !eng->multi_leg) ||
                    eng->pair_locked)) {
                const Side        pside = eng->keeper.side();
                // A3: anchor the TP/SL bracket on the signal reference when
                // configured (and available), otherwise on the actual fill.
                Px pent = hft::tp_sl_anchor_px(
                    eng->keeper.avg_entry(), eng->signal_px,
                    eng->tp_sl_anchor_signal);
                const Px          px    = pside == Side::Buy ? tick.bid : tick.ask;
                eng->last_trade_px = px;
                // S8: move the broker-side SL to breakeven / trailing. The
                // engine TP/SL stays active as the fast path, the broker level
                // is the disaster bracket. Throttled and only ever improved.
                if (eng->broker_tp_sl_enabled &&
                    eng->stg_type != "twoleg" && eng->stg_type != "hidden" &&
                    (eng->breakeven_points > 0.0 ||
                     eng->trailing_points > 0.0)) {
                    const Nanos pnow = now_ns();
                    const Nanos pthrottle =
                        static_cast<Nanos>(eng->protect_throttle_ms) *
                        1000000LL;
                    const Px be_off = static_cast<Px>(std::llround(
                        eng->breakeven_points)) * eng->point_px;
                    const Px tr_off = static_cast<Px>(std::llround(
                        eng->trailing_points)) * eng->point_px;
                    const Px step_off = static_cast<Px>(std::llround(
                        eng->trailing_step_points)) * eng->point_px;
                    for (const auto& op : eng->open_pos) {
                        const auto key =
                            std::make_pair(eng->trade_venue, op.first);
                        const auto pit = protections.find(key);
                        if (pit == protections.end()) continue;
                        ProtectState& ps = pit->second;
                        if (ps.last_send != 0 &&
                            pnow - ps.last_send < pthrottle)
                            continue;
                        if (ps.side == Side::Buy) {
                            if (px > ps.best_px) ps.best_px = px;
                        } else if (ps.best_px == 0 || px < ps.best_px) {
                            ps.best_px = px;
                        }
                        const hft::ProtectSide pside =
                            ps.side == Side::Buy ? hft::ProtectSide::Buy
                                                 : hft::ProtectSide::Sell;
                        Px new_sl = hft::protect_breakeven_sl(
                            pside, ps.entry_px, ps.best_px, ps.sl_px, be_off);
                        new_sl = hft::protect_trailing_sl(
                            pside, ps.entry_px, ps.best_px, new_sl, tr_off);
                        if (!hft::protect_needs_request(
                                pside, ps.sl_px, ps.last_req_sl, new_sl,
                                step_off))
                            continue;
                        if (venue->protect_position(eng->trade_venue,
                                                    ps.ticket, new_sl,
                                                    ps.tp_px)) {
                            // Do NOT adopt new_sl as the live level here: the
                            // terminal may clamp it. Remember it as the last
                            // REQUESTED level so the same request is not
                            // repeated, and let the PROTECTED answer update
                            // ps.sl_px with broker truth.
                            ps.last_send   = pnow;
                            ps.last_req_sl = new_sl;
                            std::printf(
                                "PROTECT [%s] t=%llu trail request sl=%s\n",
                                eng->name.c_str(),
                                static_cast<unsigned long long>(ps.ticket),
                                px_to_string(new_sl).c_str());
                        }
                    }
                }
                bool              exit_now = false;
                bool              is_sl_exit = false; // A1: SL bypasses hold
                std::int64_t      pts = 0;
                // S13 PairSpec basket money TP/SL: aggregate BOTH hedge legs
                // on their live marks in account currency. This is evaluated
                // independently of the points target and leg arming, so a
                // widening (or already profitable) pair cannot run past the
                // operator's hard money floor.
                // S13 DrawdownPerSlot: per pair slot, the adverse move in
                // points from the slot's peak favorable combined move. A
                // breach force-closes that slot and latches new slots off
                // until restart (WP7 DrawdownPerSlot semantics; 0 = off).
                if (eng->pair_slot_dd_x > 0.0 && eng->pair_id != 0 &&
                    eng->stg_type == "twoleg" && eng->pair_locked) {
                    auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                        eng->strat.get());
                    if (tl != nullptr) {
                        const int kind = tl->slot_kind(eng->pair_id);
                        const Px gap = tl->slot_entry_gap(eng->pair_id);
                        if (gap > 0) {
                            // same unwind formula as dev_metric, scoped to
                            // this slot's kind using the live leg marks.
                            const Px unwind = kind == 0
                                ? (tl->last_b_ask() - tl->last_a_bid())
                                : (tl->last_a_ask() - tl->last_b_bid());
                            const double combined_pts =
                                static_cast<double>(gap - unwind) /
                                static_cast<double>(eng->point_px);
                            auto& st = eng->pair_slot_state;
                            if (st.pair_id != eng->pair_id) {
                                st.pair_id = eng->pair_id;
                                st.peak_pts = combined_pts;
                                st.tripped = false;
                            } else if (combined_pts > st.peak_pts) {
                                st.peak_pts = combined_pts;
                            }
                            if (!st.tripped &&
                                st.peak_pts - combined_pts >=
                                    eng->pair_slot_dd_x) {
                                st.tripped = true;
                                eng->pair_slot_dd_tripped = true;
                                std::printf(
                                    "SLOT DD [%s] pair %llu drawdown %.1f pt "
                                    "from peak %.1f - closing slot\n",
                                    eng->name.c_str(),
                                    (unsigned long long)eng->pair_id,
                                    eng->pair_slot_dd_x, st.peak_pts);
                                ui_audit(hft::UiAudit_Close, eng->name,
                                         "S13 DrawdownPerSlot breached");
                                if (twin != nullptr &&
                                    !twin->open_pos.empty())
                                    close_all_positions(
                                        twin, "pair slot drawdown");
                                close_all_positions(eng,
                                                    "pair slot drawdown");
                            }
                        }
                    }
                }
                double pair_money_pnl = 0.0;
                hft::PairMoneyExit pair_money_hit = hft::PairMoneyExit::None;
                const bool pair_money_cfg = eng->pair_tp_money > 0.0 ||
                                            eng->pair_sl_money > 0.0;
                if (pair_money_cfg) {
                    pair_money_pnl = eng->keeper.unrealized_pnl(px);
                    if (twin != nullptr)
                        pair_money_pnl += twin->keeper.unrealized_pnl(
                            twin->last_trade_px);
                    pair_money_hit = hft::pair_money_exit(
                        pair_money_pnl, eng->pair_tp_money,
                        eng->pair_sl_money);
                }
                // MOMENTUM EXIT (OneLeg): close when fast momentum reverses
                // against the position, NOT on a TP/SL price or leg arm. This
                // is the "exit because momentum ended" semantic.
                bool momentum_exit_handled = false;
                bool lead_decay_exit = false;
                if (eng->exit_mode == "momentum") {
                    auto* mo = dynamic_cast<MomentumArbitrageStrategy*>(
                        eng->strat.get());
                    if (mo != nullptr) {
                        pts = pside == Side::Buy ? (px - pent) / eng->point_px
                                                 : (pent - px) / eng->point_px;
                        bool rev = mo->momentum_reversed(
                            eng->momentum_exit_points);
                        // Optional safety: still honour the gap-based widen
                        // stop if configured, so a runaway gap is capped.
                        if (!rev && eng->exit_gap_widen_points > 0)
                            rev = mo->gap_converged(0.0,
                                static_cast<double>(eng->exit_gap_widen_points));
                        exit_now = rev;
                        if (rev &&
                            mo->live_gap_convergence_points() < 0.0)
                            is_sl_exit = true; // adverse => bypass hold
                        momentum_exit_handled = true;
                    } else if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                                   eng->strat.get())) {
                        // TwoLeg momentum exit: the pair profits as the gap
                        // closes; close when gap momentum reverses (convergence
                        // begun). dev_metric() > 0 would also be a TP; here we
                        // act on momentum, not on a price level.
                        pts = static_cast<std::int64_t>(
                            std::llround(tl->dev_metric()));
                        exit_now = tl->momentum_reversed(
                            eng->momentum_exit_points);
                        momentum_exit_handled = true;
                    }
                }
                if (!momentum_exit_handled) {
                if (eng->exit_mode == "combined_gap") {
                    // per-leg profit points arm the pair exit (MaxTP/SL —
                    // latch: once armed, the pair is held until the combined
                    // target is reached; there is NO loss-side pair stop —
                    // the hedge is held)
                    pts = pside == Side::Buy ? (px - pent) / eng->point_px
                                             : (pent - px) / eng->point_px;
                    if (pts >= eng->leg_tp || pts <= -eng->leg_sl) {
                        eng->pair_armed = true;
                        if (twin != nullptr) twin->pair_armed = true;
                    }
                    const std::int64_t gap_pts = static_cast<std::int64_t>(
                        std::llround(eng->strat->dev_metric()));
                    const std::int64_t exit_slip_pts =
                        eng->smart_close_adjust_tpsl
                            ? eng->exit_slip_pts
                            : 0;
                    const std::int64_t target =
                        hft::smart_close_target_pts(
                            eng->combined_target, exit_slip_pts);
                    exit_now = eng->pair_armed &&
                               gap_pts >= target;
                } else if (eng->exit_mode == "at_mean") {
                    pts = static_cast<std::int64_t>(std::llround(
                        eng->strat->dev_metric()));
                    exit_now = pts <= eng->exit_dev && pts >= -eng->exit_dev;
                } else {
                    pts = pside == Side::Buy ? (px - pent) / eng->point_px
                                             : (pent - px) / eng->point_px;
                    const std::int64_t exit_slip_pts =
                        eng->smart_close_adjust_tpsl
                            ? eng->exit_slip_pts
                            : 0;
                    const std::int64_t eff_tp =
                        hft::smart_close_tp_pts(eng->tp_points, exit_slip_pts);
                    const std::int64_t eff_sl =
                        hft::smart_close_sl_pts(eng->sl_points, exit_slip_pts);
                    exit_now = pts >= eff_tp || pts <= -eff_sl;
                    // A1: record an SL-triggered exit so the hold gate can be
                    // bypassed for it (TP still waits for MinOrderTime).
                    if (pts <= -eff_sl) is_sl_exit = true;
                }
                } // !momentum_exit_handled
                if (!exit_now &&
                    eng->stg_type == "leadlag_persistence") {
                    auto* lp = dynamic_cast<LeadLagPersistenceStrategy*>(
                        eng->strat.get());
                    if (lp != nullptr && lp->lead_decay_hit()) {
                        exit_now = true;
                        lead_decay_exit = true;
                        pts = pside == Side::Buy
                                  ? (px - pent) / eng->point_px
                                  : (pent - px) / eng->point_px;
                    }
                }
                // A4: gap-convergence exit (TP-style; follows hold, never
                // blocks SL). Requires the configured start delay to elapse.
                // For OneLeg this measures the LIVE fast-vs-slow gap (slow
                // catching up), matching the intended "close when slow nears
                // fast" behaviour; other strategies use the PnL-vs-entry metric.
                if (!exit_now && eng->entry_filled_ns != 0 &&
                    (eng->close_gap_start_delay_ms == 0 ||
                     now_ns() - eng->entry_filled_ns >=
                         static_cast<Nanos>(eng->close_gap_start_delay_ms) *
                             1000000LL)) {
                    const bool is_oneleg =
                        eng->stg_type == "momentum" ||
                        dynamic_cast<MomentumArbitrageStrategy*>(
                            eng->strat.get()) != nullptr;
                    if (is_oneleg) {
                        auto* mo = dynamic_cast<MomentumArbitrageStrategy*>(
                            eng->strat.get());
                        if (mo != nullptr &&
                            mo->gap_converged(
                                eng->use_close_gap
                                    ? static_cast<double>(eng->close_gap_points)
                                    : 0.0,
                                static_cast<double>(
                                    eng->exit_gap_widen_points))) {
                            exit_now = true;
                            if (!eng->use_close_gap ||
                                mo->live_gap_convergence_points() < 0.0)
                                is_sl_exit = true; // gap widened => treat as SL
                            static Nanos last_cgap_log = 0;
                            const Nanos cg_now = now_ns();
                            if (cg_now - last_cgap_log > 2000000000LL) {
                                last_cgap_log = cg_now;
                                std::printf(
                                    "GAPEXIT [%s] conv=%.1f pt (close_gap=%s "
                                    "%.0f, widen=%.0f)\n",
                                    eng->name.c_str(),
                                    mo->live_gap_convergence_points(),
                                    eng->use_close_gap ? "on" : "off",
                                    static_cast<double>(eng->close_gap_points),
                                    static_cast<double>(
                                        eng->exit_gap_widen_points));
                            }
                        }
                    } else if (eng->use_close_gap && eng->close_gap_points > 0 &&
                               eng->strat->close_gap_hit(
                                   static_cast<double>(eng->close_gap_points))) {
                        exit_now = true;
                        static Nanos last_cgap_log = 0;
                        const Nanos cg_now = now_ns();
                        if (cg_now - last_cgap_log > 2000000000LL) {
                            last_cgap_log = cg_now;
                            std::printf("CLOSEGAP [%s] hit >= %lld pt\n",
                                        eng->name.c_str(),
                                        static_cast<long long>(
                                            eng->close_gap_points));
                        }
                    }
                }
                if (!exit_now && pair_money_hit != hft::PairMoneyExit::None) {
                    exit_now = true;
                    if (pair_money_hit == hft::PairMoneyExit::StopLoss)
                        is_sl_exit = true;  // A1: money SL bypasses hold
                    static Nanos last_pair_money_log = 0;
                    const Nanos money_now = now_ns();
                    if (money_now - last_pair_money_log > 2000000000LL) {
                        last_pair_money_log = money_now;
                        std::printf(
                            "PAIR  [%s] money %s pnl=%.2f tp=%.2f sl=%.2f\n",
                            eng->name.c_str(),
                            pair_money_hit == hft::PairMoneyExit::StopLoss
                                ? "SL" : "TP",
                            pair_money_pnl, eng->pair_tp_money,
                            eng->pair_sl_money);
                    }
                }
                // dedicated close test: force the exit N seconds after the
                // entry fill, regardless of TP/SL
                if (!exit_now && eng->close_after_sec > 0 &&
                    eng->entry_filled_ns != 0 &&
                    now_ns() - eng->entry_filled_ns >=
                        static_cast<Nanos>(eng->close_after_sec) * 1000000000LL) {
                    exit_now = true;
                    pts = pside == Side::Buy ? (px - pent) / eng->point_px
                                             : (pent - px) / eng->point_px;
                }
                // a broker-rejected close keeps its ticket; do not hammer it
                if (exit_now && eng->close_retry_ns != 0 &&
                    now_ns() < eng->close_retry_ns)
                    exit_now = false;
                // A2/S4 exit-side spread filter: hold a TP/gap close while a
                // leg's book is abnormally wide. A stop-loss is never gated
                // (is_sl_exit), feed health must never trap a position, and the
                // forced close test is exempt.
                //   - one-leg momentum keeps its historical gate unconditionally
                //   - TwoLeg/MultiLeg gate only when use_exit_spread_gate is on
                if (exit_now && !is_sl_exit && !lead_decay_exit &&
                    eng->close_after_sec <= 0) {
                    const bool momentum =
                        dynamic_cast<MomentumArbitrageStrategy*>(
                            eng->strat.get()) != nullptr;
                    if ((momentum || eng->use_exit_spread_gate) &&
                        !eng->strat->exit_spread_ok()) {
                        exit_now = false;
                        static Nanos last_gap_hold_log = 0;
                        const Nanos gap_now = now_ns();
                        if (gap_now - last_gap_hold_log >
                            2000000000LL) {
                            last_gap_hold_log = gap_now;
                            std::printf(
                                "HOLD  [%s] exit gated: spread too wide "
                                "%.1f pt\n",
                                eng->name.c_str(),
                                static_cast<double>(tick.ask - tick.bid) /
                                    static_cast<double>(eng->point_px));
                        }
                    }
                }
                if (exit_now) {
                    // WP7 MinOrderTime + Randomized Closure: exits (TP/SL,
                    // reverse gap, timer, forced close) wait until the
                    // per-position deadline. Keeps holding times non-constant.
                    // A hedge pair closes as one unit, so the later leg's
                    // deadline gates both.
                    const Nanos now_exit = now_ns();
                    Nanos hold_until = eng->close_allowed_ns;
                    if (twin != nullptr &&
                        twin->close_allowed_ns > hold_until)
                        hold_until = twin->close_allowed_ns;
                    // A1: a stop-loss must not be held by MinOrderTime /
                    // randomized closure. TP/gap closes keep the hold policy.
                    const bool gate_open = hft::exit_gate_open(
                        now_exit, hold_until, is_sl_exit || lead_decay_exit,
                        eng->protect_sl_from_hold);
                    if (!gate_open) {
                        static Nanos last_hold_log = 0;
                        if (now_exit - last_hold_log > 2000000000LL) {
                            last_hold_log = now_exit;
                            std::printf("HOLD  [%s] exit gated %.0fms (MinOrderTime/random)\n",
                                        eng->name.c_str(),
                                        static_cast<double>(hold_until -
                                                           now_exit) / 1e6);
                        }
                    } else {
                        eng->close_allowed_ns = 0;
                        if (twin != nullptr) twin->close_allowed_ns = 0;
                        // close EVERY open ticket (stacked pairs = several
                        // positions per engine on hedging accounts). A twoleg
                        // pair is one position: close the sibling leg in the
                        // same pass so a winning leg can never run naked.
                        if (twin != nullptr && !twin->open_pos.empty())
                            close_all_positions(twin,
                                                eng->exit_mode.c_str());
                        close_all_positions(eng, eng->exit_mode.c_str());
                    }
                }
            }

            // Position awareness: feed the engine book into the strategy
            // before it evaluates, so position-aware modes see fresh state.
            if (eng->strat != nullptr)
                eng->strat->on_position(eng->keeper.net_lots());
            // Position-aware momentum needs the keeper entry price for its
            // exit metric; expose it through the strategy's own state via a
            // second hook when the strategy opted in.
            if (eng->position_aware_momentum && eng->strat != nullptr) {
                if (auto* mo = dynamic_cast<MomentumArbitrageStrategy*>(
                        eng->strat.get()))
                    mo->set_position_entry(eng->keeper.open()
                                               ? eng->keeper.avg_entry()
                                               : 0);
            }
            // C: cross-venue ML gate. If enabled for this twoleg engine, score
            // the CURRENT two-leg quotes and forward a verdict before the
            // strategy evaluates. Default off (ml_gate_on false) -> no-op.
            if (eng->ml_gate_on && eng->ml_gate_model.valid() &&
                eng->stg_type == "twoleg") {
                auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                    eng->strat.get());
                if (tl != nullptr) {
                    const auto qa = venue_quotes.find(eng->trade_venue);
                    const auto qb = venue_quotes.find(eng->ml_legb_venue);
                    if (qa != venue_quotes.end() &&
                        qb != venue_quotes.end()) {
                        const bool b_changed =
                            qb->second.ts_ns == tick.receive_ts_ns &&
                            tick.venue_id == eng->ml_legb_venue;
                        const bool allow = hft::pair_verdict(
                            eng->ml_scorer, qa->second.bid, qa->second.ask,
                            qb->second.bid, qb->second.ask, tick.receive_ts_ns,
                            b_changed, eng->ml_gate_model);
                        tl->set_ml_gate(true);
                        tl->set_ml_verdict(allow);
                        // Observability: count decisions and, when a real
                        // candidate is vetoed, journal it (throttled so a busy
                        // book cannot flood the file).
                        if (allow) {
                            metrics_snap.ml_gate_allows_total.fetch_add(
                                1, std::memory_order_relaxed);
                        } else {
                            metrics_snap.ml_gate_vetoes_total.fetch_add(
                                1, std::memory_order_relaxed);
                            static Nanos last_veto_log = 0;
                            const Nanos vnow = tick.receive_ts_ns;
                            if (vnow - last_veto_log >= 1000000000LL) {
                                last_veto_log = vnow;
                                ojournal.append_ml_gate(
                                    eng->name, false, 0,
                                    tl->last_gap_points(), vnow);
                            }
                        }
                    }
                }
            }

            eng->strat->on_tick(tick);

            // M1: apply gap-convergence labels the strategy resolved on this
            // tick. When M1 labelling is on, it replaces the PnL label at close
            // (the close path below skips its update). Labels are applied here
            // — right after on_tick, on the same loop thread — so the model
            // tracks the gap outcome independently of the execution venue.
            if (eng->stg_type == "ml_alpha") {
                if (auto* ml_stg =
                        dynamic_cast<MlAlphaStrategy*>(eng->strat.get())) {
                    for (auto& rl : ml_stg->take_resolved_labels()) {
                        if (ml_stg->update_with_label(rl.first, rl.second))
                            metrics_snap.ml_online_updates_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                }
            }

            if (auto sig = eng->strat->poll_signal()) {
                // S3: a stopped or paused tab is not entitled to a signal.
                // The strategy still sees ticks above so open legs can exit.
                if (eng->instance != nullptr &&
                    eng->instance->state() != hft::InstanceState::Running) {
                    continue;
                }
                ++eng->signals; // count even when a gate below blocks it
                const double sig_edge_pts =
                    sig->edge_points > 0.0 ? sig->edge_points
                                           : cfg.min_gap_points;
                // S12: size every entry through the same volume policy.
                double equity_now = cfg.account_equity;
                for (const auto& e2 : engines)
                    equity_now += e2->keeper.realized_pnl() +
                                  e2->keeper.unrealized_pnl(e2->last_trade_px);
                const double contract_now = eng->contract_size;
                hft::VolumeSpec vspec{};
                vspec.fixed_lots      = cfg.lot;
                vspec.risk_pct        = cfg.volume_risk_pct;
                vspec.equity          = equity_now;
                // Risk basis: if a gap-based stop is configured
                // (<SYM>.exit_gap_widen_points > 0), size against THAT since it
                // is the real invalidation distance for a gap/momentum trade;
                // otherwise fall back to the price SL. This lets momentum/gap
                // modes size by the gap stop without a price SL.
                const double gap_stop =
                    static_cast<double>(eng->exit_gap_widen_points);
                vspec.stop_points =
                    gap_stop > 0.0 ? gap_stop
                                   : static_cast<double>(eng->sl_points);
                vspec.point_value_lot = contract_now * cfg.point;
                vspec.equity_divider  = cfg.volume_equity_divider;
                vspec.min_lots        = cfg.volume_min_lots;
                vspec.max_lots        = cfg.volume_max_lots;
                vspec.lot_step        = cfg.volume_step_lots;
                if (eng->spec_known) {
                    // S12: broker truth replaces the copied config values.
                    vspec.min_lots = static_cast<double>(eng->spec_min_lots) /
                                     static_cast<double>(LOT_SCALE);
                    vspec.max_lots = static_cast<double>(eng->spec_max_lots) /
                                     static_cast<double>(LOT_SCALE);
                    vspec.lot_step = static_cast<double>(eng->spec_lot_step) /
                                     static_cast<double>(LOT_SCALE);
                }
                const Lots sized_qty = hft::size_volume(vspec);
                if (sized_qty <= 0) {
                    std::printf("SKIP  [%s] volume sizes to 0\n",
                                eng->name.c_str());
                    continue;
                }
                if (cfg.volume_risk_pct > 0.0 ||
                    cfg.volume_equity_divider > 0.0) {
                    static Nanos last_vol_log = 0;
                    if (now_ns() - last_vol_log > 5000000000LL) {
                        last_vol_log = now_ns();
                        std::printf(
                            "VOLUME [%s] %s equity=%.2f -> %s "
                            "(min=%.2f max=%.2f step=%.2f)\n",
                            eng->name.c_str(),
                            cfg.volume_risk_pct > 0.0 ? "risk" : "divider",
                            equity_now,
                            lots_to_string(sized_qty).c_str(),
                            cfg.volume_min_lots, cfg.volume_max_lots,
                            cfg.volume_step_lots);
                    }
                }
                sig->qty = sized_qty;
                // startup readiness gate — no entries until everything wired
                if (!entries_enabled) continue;
                if (entries_paused) continue;          // UI pause/resume control
                if (eng->stopped) continue;            // UI per-engine start/stop
                if (eng->paused) continue;             // S3 operator hold
                if (eng->instance != nullptr &&
                    eng->instance->state() != hft::InstanceState::Running)
                    continue;                          // S3 tab lifecycle
                // S12: configured S11 fill is not offered by this terminal's
                // symbol -> no new entries; exits still run with Auto fill.
                if (eng->spec_fill_blocked) continue;
                // S7: after a broker/book mismatch, keep entries off for the
                // resume window; exits and risk management continue.
                if (now_ns() < eng->emergency_resume_ns) continue;
                // S20/S22: per-processor entry gate (global or named profile).
                // Exits above are never gated. An unresolved link blocks.
                const hft::ScheduleConfig* sched =
                    schedule_for_instance(eng->instance);
                if (sched == nullptr) continue;
                if (sched->enabled &&
                    !hft::schedule_entries_open(*sched, now_ns()))
                    continue;
                // S7 Session Control: a latched points drawdown keeps NEW
                // entries off until restart. Exits above already ran.
                const auto sess_it = session_controls.find(eng->symbol);
                if (sess_it != session_controls.end() &&
                    sess_it->second.blocked()) {
                    metrics_snap.risk_rejected.fetch_add(1,
                        std::memory_order_relaxed);
                    risk_audit(eng->name, "session-control",
                               "points drawdown latched; restart to resume");
                    continue;
                }
                // S5 external-provider Execution Control is folded into the
                // per-tick entries_enabled gate above, so a slow/offline
                // probe pauses NEW entries globally but never stops exits,
                // recovery, or the reconciler.
                const bool own_exec_blocked =
                    !cfg.exec_probe_enabled && eng->exec_guard.blocked();
                if (own_exec_blocked || eng->slip_guard.blocked()) {
                    static Nanos last_guard_log = 0;
                    if (now_ns() - last_guard_log > 5000000000LL) {
                        last_guard_log = now_ns();
                        std::printf("GUARD [%s] entries paused (%s) - restart to resume\n",
                                    eng->name.c_str(),
                                    own_exec_blocked ? "execution control"
                                                     : "slippage control");
                    }
                    metrics_snap.risk_rejected.fetch_add(1, std::memory_order_relaxed);
                    risk_audit(eng->name,
                               own_exec_blocked ? "exec-control"
                                                : "slip-control",
                               "guard latched; restart to resume");
                    continue;
                }
                if (dd_guard.breached(cfg.max_drawdown_pct)) {
                    metrics_snap.risk_rejected.fetch_add(1, std::memory_order_relaxed);
                    risk_audit(eng->name, "drawdown",
                               "max drawdown breached");
                    continue;
                }
                if (cfg.max_vol_points > 0) {
                    const auto vf = vol_filters.find(eng->symbol);
                    if (vf != vol_filters.end() &&
                        !vf->second.ok(eng->point_px, cfg.max_vol_points)) {
                        metrics_snap.risk_rejected.fetch_add(1,
                            std::memory_order_relaxed);
                        risk_audit(eng->name, "volatility",
                                   "max_vol_points filter rejected entry");
                        continue;
                    }
                }
                if (cfg.account_leverage > 0.0 && cfg.max_margin > 0.0) {
                    double used = 0.0;
                    for (const auto& e2 : engines) {
                        if (e2->open_pos.empty()) continue;
                        const double c2 = e2->contract_size;
                        const Lots nl = e2->keeper.net_lots() < 0
                                            ? -e2->keeper.net_lots()
                                            : e2->keeper.net_lots();
                        used += hft::MarginModel::required(
                            nl, c2, e2->keeper.avg_entry(), cfg.account_leverage);
                    }
                    const double c2 = eng->contract_size;
                    const double need = used + hft::MarginModel::required(
                        sig->qty, c2, sig->reference_price, cfg.account_leverage);
                    if (need > cfg.max_margin) {
                        metrics_snap.risk_rejected.fetch_add(1,
                            std::memory_order_relaxed);
                        char why[96];
                        std::snprintf(why, sizeof(why),
                                      "need %.2f > max_margin %.2f",
                                      need, cfg.max_margin);
                        risk_audit(eng->name, "margin", why);
                        continue;
                    }
                }
                if (cfg.max_notional > 0) {
                    const double contract = eng->contract_size;
                    const double notional = hft::CreditLimit::notional(
                        sig->qty, contract, sig->reference_price);
                    if (!hft::CreditLimit::allow(notional, cfg.max_notional)) {
                        metrics_snap.risk_rejected.fetch_add(1,
                            std::memory_order_relaxed);
                        char why[96];
                        std::snprintf(why, sizeof(why),
                                      "notional %.2f > max %.2f",
                                      notional, cfg.max_notional);
                        risk_audit(eng->name, "notional", why);
                        continue;
                    }
                }
                const double sym_notional =
                    limits.max_notional_for(eng->symbol);
                if (sym_notional > 0.0) {
                    const double notional = hft::CreditLimit::notional(
                        sig->qty, eng->contract_size, sig->reference_price);
                    if (!hft::CreditLimit::allow(notional, sym_notional)) {
                        metrics_snap.risk_rejected.fetch_add(
                            1, std::memory_order_relaxed);
                        char why[96];
                        std::snprintf(why, sizeof(why),
                                      "notional %.2f > symbol cap %.2f",
                                      notional, sym_notional);
                        risk_audit(eng->name, "notional-symbol", why);
                        continue;
                    }
                }
                // TwoLeg: both engines share the same spread strategy; each
                // executes only the side for its own venue (single-leg
                // strategies always signal their own venue, so this is a no-op).
                if (sig->venue_id != eng->trade_venue) continue;
                // S14: one synthetic spread per symbol. Other multi-leg
                // engines may see the same N-book; never stack a second pair
                // while any leg is open or still in flight.
                if (eng->multi_leg || eng->hidden_mode) {
                    bool group_busy = false;
                    for (const auto& e2 : engines) {
                        if (e2.get() == eng || e2->symbol != eng->symbol)
                            continue;
                        if (!e2->multi_leg && !e2->hidden_mode) continue;
                        if (e2->pair_locked || !e2->open_pos.empty() ||
                            e2->keeper.busy(now_ns())) {
                            group_busy = true;
                            break;
                        }
                    }
                    if (group_busy) continue;
                }
                // The triggering engine itself must be flat as well: after a
                // hidden release it still carries the surviving primary leg.
                if ((eng->multi_leg || eng->hidden_mode) &&
                    (eng->pair_locked || !eng->open_pos.empty() ||
                     eng->keeper.busy(now_ns())))
                    continue;
                if (eng->keeper.busy(now_ns())) continue; // own order in flight

                // S13 slots/grid: a tripped DrawdownPerSlot blocks new
                // slots until restart (open legs keep their normal exits).
                // WaitBeforeNewSlot lives in the strategy so the timer is
                // stamped by evaluating ticks; slot count is enforced there.
                if (eng->pair_slot_dd_tripped) {
                    static Nanos last_slot_dd_log = 0;
                    if (now_ns() - last_slot_dd_log > 5000000000LL) {
                        std::printf(
                            "SKIP  [%s] S13 slot drawdown latched - restart "
                            "to resume\n", eng->name.c_str());
                        last_slot_dd_log = now_ns();
                    }
                    continue;
                }

                // Twin engine for the mirror leg (stacking allowed — the twin
                // may already carry legs; each fill is its own hedged ticket).
                SymbolEngine* twin = nullptr;
                if ((eng->stg_type == "twoleg" ||
                     eng->stg_type == "hidden") && eng->hedge_mirror) {
                    if (sig->hedge_venue_id != 0 &&
                        (eng->multi_leg || eng->hidden_mode)) {
                        // S14/S15: the strategy chose the hedge venue.
                        for (const auto& e2 : engines)
                            if (e2->symbol == eng->symbol &&
                                e2.get() != eng &&
                                e2->trade_venue == sig->hedge_venue_id &&
                                ((eng->multi_leg && e2->multi_leg) ||
                                 (eng->hidden_mode && e2->hidden_mode)))
                                twin = e2.get();
                    } else if (eng->multi_leg) {
                        // No explicit hedge venue: pick any sibling leg.
                        for (const auto& e2 : engines)
                            if (e2->symbol == eng->symbol &&
                                e2.get() != eng && e2->multi_leg) {
                                twin = e2.get();
                                break;
                            }
                    } else if (eng->hidden_mode) {
                        const auto& hp = hidden_plans[eng->symbol];
                        for (const auto& e2 : engines)
                            if (e2->symbol == eng->symbol &&
                                e2.get() != eng && e2->hidden_mode &&
                                e2->trade_venue == hp.hedge_venue)
                                twin = e2.get();
                    } else {
                        const std::uint32_t mirror_venue =
                            eng->trade_venue == cfg.slow_venue_id
                                ? cfg.legb_venue_id
                                : cfg.slow_venue_id;
                        for (const auto& e2 : engines)
                            if (e2->symbol == eng->symbol &&
                                e2->stg_type == "twoleg" &&
                                e2->trade_venue == mirror_venue)
                                twin = e2.get();
                    }
                    if (twin == nullptr || twin == eng) {
                        std::printf("SKIP  [%s] no twin engine for hedge pair\n",
                                    eng->name.c_str());
                        continue;
                    }
                }
                const bool pair_entry = twin != nullptr;

                // Rule #2 — on a new gap event:
                //   any leg met its MaxTP/SL  -> HOLD (combined target running)
                //   otherwise                -> stack another hedge pair up to
                //                               max_open_positions, with the
                //                               min_order_spacing_sec cooldown
                bool any_armed = false;
                std::size_t open_count = 0;
                for (const auto& e2 : engines)
                    if (e2->symbol == eng->symbol) {
                        if (!e2->open_pos.empty()) ++open_count;
                        if (e2->pair_armed) any_armed = true;
                    }
                if (any_armed) {
                    static Nanos last_hold = 0;
                    if (now_ns() - last_hold > 5000000000LL) {
                        std::printf("HOLD  [%s] leg MaxTP/SL met — running combined target %lld pts\n",
                                    eng->symbol.c_str(),
                                    static_cast<long long>(eng->combined_target));
                                    ui_audit(hft::UiAudit_Hold, eng->symbol, "leg MaxTP/SL met - holding for combined target");
                        last_hold = now_ns();
                    }
                    continue;
                }
                if (open_count >=
                    static_cast<std::size_t>(limits.max_open_positions)) {
                    static Nanos last_cap = 0;
                    if (now_ns() - last_cap > 5000000000LL) {
                        std::printf("SKIP  [%s] max_open_positions=%d reached (%zu open)\n",
                                    eng->symbol.c_str(),
                                    limits.max_open_positions, open_count);
                        last_cap = now_ns();
                    }
                    continue;
                }
                const bool both_fresh = stale_limit_ns <= 0 ||
                    ([&] {
                        const auto check = [&](std::uint32_t v) {
                            const auto it = last_tick_ns.find(v);
                            return it != last_tick_ns.end() &&
                                   now_ns() - it->second <= stale_limit_ns;
                        };
                        // per-engine venue set (TwoLeg: broker A + B legs;
                        // momentum: fast + slow) — a missing set entry fails
                        // closed, so unconfigured venues never pass stale.
                        for (const std::uint32_t v : eng->fresh_venues)
                            if (!check(v)) return false;
                        // S16: execution venues above must all be fresh;
                        // reference providers only need one live source.
                        if (!eng->fresh_any_venues.empty()) {
                            bool any_fresh = false;
                            for (const std::uint32_t v :
                                 eng->fresh_any_venues)
                                if (check(v)) { any_fresh = true; break; }
                            if (!any_fresh) return false;
                        }
                        return true;
                    })();
                if (!both_fresh) {
                    if (!stale_warned) {
                        std::printf("STALE  venue data — entries gated (limit %.1fs)\n",
                                    cfg.stale_limit_sec);
                        stale_warned = true;
                    }
                    metrics_snap.stale_gated.fetch_add(1, std::memory_order_relaxed);
                    risk_audit(eng->name, "stale-feed",
                               "venue data older than stale_limit");
                    continue;
                }
                stale_warned = false;
                double total_realized = 0.0;
                for (const auto& e : engines)
                    total_realized += e->keeper.realized_pnl();
                if (total_realized < -limits.max_daily_loss) {
                    std::printf("REJECT [%s] max daily loss breached\n",
                                eng->name.c_str());
                    metrics_snap.risk_rejected.fetch_add(
                        1, std::memory_order_relaxed);
                    risk_audit(eng->name, "daily-loss",
                               "max daily loss breached");
                    continue;
                }
                // The mirror leg is a real entry on another account: it must
                // pass the same account gates BEFORE the primary is sent,
                // otherwise a rejected mirror leaves an unhedged primary.
                Signal msig{};
                if (pair_entry) {
                    // A pair is one position on each of two venues. S14 may
                    // carry N reference legs, but only the cheap/rich two
                    // actually hold a position.
                    const int pair_slots = 2;
                    if (limits.max_open_positions < pair_slots) {
                        std::printf("REJECT [%s] hedge pair needs %d open "
                                    "slots (max_open_positions=%d)\n",
                                    eng->name.c_str(), pair_slots,
                                    limits.max_open_positions);
                        metrics_snap.risk_rejected.fetch_add(
                            1, std::memory_order_relaxed);
                        risk_audit(eng->name, "pair-slots",
                                   "hedge pair needs 2 open slots");
                        continue;
                    }
                    if (twin->stopped) {
                        std::printf("REJECT [%s] twin %s is stopped\n",
                                    eng->name.c_str(), twin->name.c_str());
                        metrics_snap.risk_rejected.fetch_add(
                            1, std::memory_order_relaxed);
                        risk_audit(eng->name, "twin-stopped",
                                   "hedge leg " + twin->name +
                                       " is stopped");
                        continue;
                    }
                    if (twin->spec_fill_blocked) {
                        std::printf("REJECT [%s] twin %s fill mode "
                                    "unsupported by broker\n",
                                    eng->name.c_str(), twin->name.c_str());
                        metrics_snap.risk_rejected.fetch_add(
                            1, std::memory_order_relaxed);
                        risk_audit(eng->name, "twin-fill",
                                   "hedge leg fill mode unsupported");
                        continue;
                    }
                    // S12: both legs must be legal on the twin's real broker
                    // grid. Reject rather than silently growing the hedge
                    // above the sized/config risk.
                    if (twin->spec_known &&
                        (sig->qty < twin->spec_min_lots ||
                         sig->qty > twin->spec_max_lots ||
                         (twin->spec_lot_step > 0 &&
                          sig->qty % twin->spec_lot_step != 0))) {
                        std::printf(
                            "REJECT [%s] hedge qty=%s outside twin %s "
                            "broker grid %s..%s step=%s\n",
                            eng->name.c_str(),
                            lots_to_string(sig->qty).c_str(),
                            twin->name.c_str(),
                            lots_to_string(twin->spec_min_lots).c_str(),
                            lots_to_string(twin->spec_max_lots).c_str(),
                            lots_to_string(twin->spec_lot_step).c_str());
                        metrics_snap.risk_rejected.fetch_add(
                            1, std::memory_order_relaxed);
                        char why[96];
                        std::snprintf(
                            why, sizeof(why),
                            "qty %s outside twin broker grid",
                            lots_to_string(sig->qty).c_str());
                        risk_audit(eng->name, "twin-grid", why);
                        continue;
                    }
                    if (twin->keeper.busy(now_ns())) {
                        std::printf("SKIP  [%s] twin %s has an order in "
                                    "flight\n", eng->name.c_str(),
                                    twin->name.c_str());
                        continue;
                    }
                    if (twin->exec_guard.blocked() ||
                        twin->slip_guard.blocked()) {
                        std::printf(
                            "GUARD [%s] hedge blocked (%s)\n",
                            twin->name.c_str(),
                            twin->exec_guard.blocked()
                                ? "execution control"
                                : "slippage control");
                        metrics_snap.risk_rejected.fetch_add(
                            1, std::memory_order_relaxed);
                        risk_audit(twin->name, "guard",
                                   twin->exec_guard.blocked()
                                       ? "execution control latched"
                                       : "slippage control latched");
                        continue;
                    }
                    msig = *sig;
                    msig.venue_id = twin->trade_venue;
                    msig.side = sig->side == Side::Buy ? Side::Sell
                                                      : Side::Buy;
                    msig.hedge_venue_id = 0;
                    msig.reference_price =
                        twin->last_trade_px != 0 ? twin->last_trade_px
                                                : sig->reference_price;
                    if (cfg.account_leverage > 0.0 &&
                        cfg.max_margin > 0.0) {
                        double used = 0.0;
                        for (const auto& e2 : engines) {
                            if (e2->open_pos.empty()) continue;
                            const double c2 = e2->contract_size;
                            const Lots nl = e2->keeper.net_lots() < 0
                                                ? -e2->keeper.net_lots()
                                                : e2->keeper.net_lots();
                            used += hft::MarginModel::required(
                                nl, c2, e2->keeper.avg_entry(),
                                cfg.account_leverage);
                        }
                        const double need =
                            used +
                            hft::MarginModel::required(
                                sig->qty, eng->contract_size,
                                sig->reference_price,
                                cfg.account_leverage) +
                            hft::MarginModel::required(
                                msig.qty, twin->contract_size,
                                msig.reference_price,
                                cfg.account_leverage);
                        if (need > cfg.max_margin) {
                            std::printf(
                                "REJECT [%s] hedge pair margin %.2f > "
                                "%.2f\n", eng->name.c_str(), need,
                                cfg.max_margin);
                            metrics_snap.risk_rejected.fetch_add(
                                1, std::memory_order_relaxed);
                            char why[96];
                            std::snprintf(why, sizeof(why),
                                          "pair margin %.2f > %.2f",
                                          need, cfg.max_margin);
                            risk_audit(eng->name, "margin", why);
                            continue;
                        }
                    }
                    const double mirror_cap =
                        limits.max_notional_for(twin->symbol);
                    if (cfg.max_notional > 0.0) {
                        const double c2 = twin->contract_size;
                        const double mirror_notional =
                            hft::CreditLimit::notional(
                                msig.qty, c2, msig.reference_price);
                        if (!hft::CreditLimit::allow(
                                mirror_notional, cfg.max_notional)) {
                            std::printf(
                                "REJECT [%s] mirror notional %.2f > "
                                "%.2f\n", twin->name.c_str(),
                                mirror_notional, cfg.max_notional);
                            metrics_snap.risk_rejected.fetch_add(
                                1, std::memory_order_relaxed);
                            char why[96];
                            std::snprintf(
                                why, sizeof(why),
                                "mirror notional %.2f > max %.2f",
                                mirror_notional, cfg.max_notional);
                            risk_audit(twin->name, "notional", why);
                            continue;
                        }
                    }
                    if (mirror_cap > 0.0) {
                        const double mirror_notional =
                            hft::CreditLimit::notional(
                                msig.qty, twin->contract_size,
                                msig.reference_price);
                        if (!hft::CreditLimit::allow(mirror_notional,
                                                     mirror_cap)) {
                            std::printf("REJECT [%s] mirror notional %.2f > "
                                        "symbol cap %.2f\n",
                                        twin->name.c_str(), mirror_notional,
                                        mirror_cap);
                            metrics_snap.risk_rejected.fetch_add(
                                1, std::memory_order_relaxed);
                            char why[96];
                            std::snprintf(why, sizeof(why),
                                          "mirror notional %.2f > symbol cap "
                                          "%.2f",
                                          mirror_notional, mirror_cap);
                            risk_audit(twin->name, "notional-symbol", why);
                            continue;
                        }
                    }
                }
                // Account risk gates run last, after every non-mutating
                // preflight. A pair consumes one acceptance at EACH account
                // only when both checks pass.
                const Nanos risk_now = now_ns();
                if (pair_entry) {
                    if (!eng->risk.check(*sig, eng->keeper.net_lots(),
                                         eng->keeper.realized_pnl(),
                                         risk_now)) {
                        const auto& rej = eng->risk.last_rejection();
                        std::printf("REJECT [%s] %s\n", eng->name.c_str(),
                                    rej ? rej->detail : "?");
                        metrics_snap.risk_rejected.fetch_add(
                            1, std::memory_order_relaxed);
                        risk_audit(eng->name, "risk-manager",
                                   rej ? rej->detail : "risk check rejected");
                        continue;
                    }
                    if (!twin->risk.check(msig, twin->keeper.net_lots(),
                                          twin->keeper.realized_pnl(),
                                          risk_now)) {
                        const auto& rej = twin->risk.last_rejection();
                        std::printf("REJECT [%s] mirror: %s\n",
                                    twin->name.c_str(),
                                    rej ? rej->detail : "?");
                        metrics_snap.risk_rejected.fetch_add(
                            1, std::memory_order_relaxed);
                        risk_audit(twin->name, "risk-manager",
                                   rej ? rej->detail :
                                         "mirror risk check rejected");
                        continue;
                    }
                    eng->risk.record_accept(risk_now);
                    twin->risk.record_accept(risk_now);
                } else if (!eng->risk.validate(
                               *sig, eng->keeper.net_lots(),
                               eng->keeper.realized_pnl(), risk_now)) {
                    const auto& rej = eng->risk.last_rejection();
                    std::printf("REJECT [%s] %s\n", eng->name.c_str(),
                                rej ? rej->detail : "?");
                    metrics_snap.risk_rejected.fetch_add(
                        1, std::memory_order_relaxed);
                    risk_audit(eng->name, "risk-manager",
                               rej ? rej->detail : "risk check rejected");
                    continue;
                }
                bool sor_routed = false;
                if (cfg.sor_enabled && eng->stg_type != "twoleg" && eng->stg_type != "hidden") {
                    std::vector<hft::VenueQuote> qs;
                    for (const auto vid : sor_ids) {
                        const auto qit = venue_quotes.find(vid);
                        if (qit == venue_quotes.end()) continue;
                        hft::VenueQuote q = qit->second;
                        q.fresh = stale_limit_ns <= 0 ||
                                  now_ns() - q.ts_ns <= stale_limit_ns;
                        qs.push_back(q);
                    }
                    const auto slices = sor_router.route(
                        sig->side, sig->qty, qs, venue_stats);
                    if (slices.empty()) {
                        std::printf("SOR    no fresh quote — skip entry\n");
                        continue;
                    }
                    std::size_t sor_sent = 0;
                    for (const auto& sl : slices) {
                        OrderRequest so{};
                        so.venue_id = sl.venue_id;
                        so.side = sig->side;
                        so.qty = sl.lots;
                        so.limit_price = sig->reference_price;
                        so.type = OrderType::Market;
                        so.tif = TimeInForce::FOK;
                        so.created_ns = now_ns();
                        std::strncpy(so.symbol, (eng->wire_symbol.empty()
                                                     ? sig->symbol
                                                     : eng->wire_symbol)
                                                    .c_str(),
                                     sizeof(so.symbol) - 1);
                        const auto sorid = send_tracked(so, eng);
                        if (sorid == 0) {
                            std::printf("SOR venue=%u rejected | ", sl.venue_id);
                            continue;
                        }
                        bind_order(sorid, eng);
                        if (eng->stg_type == "ml_alpha") {
                            if (auto* ms = dynamic_cast<MlAlphaStrategy*>(
                                    eng->strat.get())) {
                                const auto sn = ms->snapshot();
                                ml_pending_signal[sorid] = MlEntry{
                                    sn.score, sn.features};
                            }
                        }
                        order_edge[sorid] = sig_edge_pts;
                        eng->keeper.register_order(sorid, false, so.side, so.qty, so.limit_price);
                        std::printf("OPEN  SOR [%s] venue=%u %s %s id=%llu | ",
                                    eng->name.c_str(), sl.venue_id,
                                    so.side == Side::Buy ? "BUY" : "SELL",
                                    lots_to_string(so.qty).c_str(),
                                    (unsigned long long)sorid);
                        ++sor_sent;
                    }
                    sor_routed = sor_sent > 0;
                }
                if (sor_routed) continue;
                OrderRequest o{};
                o.venue_id    = sig->venue_id;
                o.side        = sig->side;
                o.qty         = sig->qty;
                o.limit_price = sig->reference_price;
                o.type        = OrderType::Market;
                o.tif         = TimeInForce::FOK;
                const std::string& open_type = eng->exec_policy.open_type;
                if (open_type != "market") {
                    const Px off = static_cast<Px>(std::llround(
                        eng->exec_policy.open_offset_points)) * eng->point_px;
                    if (open_type == "stop") {
                        o.type = OrderType::Stop;
                        o.limit_price = sig->side == Side::Buy
                                            ? sig->reference_price + off
                                            : sig->reference_price - off;
                    } else {
                        o.type = open_type == "postonly"
                                     ? OrderType::PostOnly
                                     : OrderType::Limit;
                        o.limit_price = sig->side == Side::Buy
                                            ? sig->reference_price - off
                                            : sig->reference_price + off;
                    }
                    o.tif = TimeInForce::GTC;
                }
                o.created_ns  = now_ns();
                std::strncpy(o.symbol, (eng->wire_symbol.empty()
                                            ? sig->symbol
                                            : eng->wire_symbol)
                                           .c_str(),
                             sizeof(o.symbol) - 1);
                if (algo_enabled) {
                    bool algo_pending = false;
                    for (const auto& aq : algo_queue)
                        if (aq.engine == eng->name) algo_pending = true;
                    if (algo_pending) continue;
                }
                if (algo_enabled && !pair_entry &&
                    sig->qty >= cfg.algo_min_qty_micro) {
                    AlgoPending ap{};
                    ap.slices = hft::plan_algo(algo_kind, sig->qty,
                                               cfg.algo_slices,
                                               cfg.algo_interval_ms);
                    ap.start_ns = now_ns();
                    ap.interval_ns = static_cast<Nanos>(cfg.algo_interval_ms) * 1000000LL;
                    ap.side = sig->side;
                    ap.venue = o.venue_id;
                    ap.ref = o.limit_price;
                    ap.edge = sig_edge_pts;
                    ap.type = o.type;
                    ap.price = o.limit_price;
                    ap.engine = eng->name;
                    std::strncpy(ap.symbol, o.symbol, sizeof(ap.symbol) - 1);
                    if (!ap.slices.empty()) {
                        std::printf("ALGO  %s [%s] qty=%s slices=%zu\n",
                                    hft::algo_kind_name(algo_kind),
                                    eng->name.c_str(),
                                    lots_to_string(sig->qty).c_str(),
                                    ap.slices.size());
                        ojournal.append_algo_plan(
                            eng->name, hft::algo_kind_name(algo_kind),
                            sig->qty, cfg.algo_slices, cfg.algo_interval_ms,
                            now_ns());
                        algo_queue.push_back(std::move(ap));
                        continue;
                    }
                }
                std::vector<Lots> entry_parts;
                if (cfg.ntrades > 1 && eng->stg_type != "twoleg" && eng->stg_type != "hidden" &&
                    !algo_enabled) {
                    const Lots vol_step = hft::volume_step_micro(vspec);
                    entry_parts = hft::split_volume(
                        sig->qty, cfg.ntrades, vol_step,
                        hft::volume_min_micro(vspec, vol_step));
                }
                if (entry_parts.empty()) entry_parts.push_back(sig->qty);

                // Freeze the entry gap on the SIGNAL tick. Reading it back
                // after the fills would pick up a newer evaluate() result.
                Px pair_gap = 0;
                if (eng->multi_leg) {
                    if (auto* ml = dynamic_cast<MultiLegSpreadStrategy*>(
                            eng->strat.get()))
                        pair_gap = ml->pair_entry_gap();
                } else if (eng->hidden_mode) {
                    if (auto* oh = dynamic_cast<OneLegHiddenStrategy*>(
                            eng->strat.get()))
                        pair_gap = oh->pair_entry_gap();
                } else if (eng->stg_type == "twoleg") {
                    if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                            eng->strat.get()))
                        pair_gap = tl->pair_entry_gap();
                }

                std::uint64_t primary_id = 0;
                for (std::size_t pi = 0; pi < entry_parts.size(); ++pi) {
                    o.qty = entry_parts[pi];
                    const auto id = send_tracked(o, eng);
                    if (id == 0) {
                        std::printf("OPEN rejected by venue (not connected?)\n");
                        continue;
                    }
                    bind_order(id, eng);
                    if (eng->stg_type == "ml_alpha") {
                        if (auto* ms = dynamic_cast<MlAlphaStrategy*>(
                                eng->strat.get())) {
                            const auto sn = ms->snapshot();
                            ml_pending_signal[id] = MlEntry{sn.score,
                                                             sn.features};
                        }
                    }
                    order_edge[id] = sig_edge_pts;
                    eng->keeper.register_order(id, /*is_exit=*/false,
                                               sig->side, o.qty,
                                               sig->reference_price);
                    if (pi == 0) primary_id = id;
                    std::printf("OPEN  sent [%s] %s ref=%s conf=%.2f id=%llu%s\n",
                                eng->name.c_str(), lots_to_string(o.qty).c_str(),
                                px_to_string(sig->reference_price).c_str(),
                                sig->confidence,
                                static_cast<unsigned long long>(id),
                                entry_parts.size() > 1 ? " (split)" : "");
                    ui_audit(hft::UiAudit_Open, eng->name,
                             "entry dispatched (parallel ORDER_INTENT)");
                }
                if (primary_id == 0) continue;

                // TwoLeg hedge pair (parallel ORDER_INTENT): the OPPOSITE entry
                // fires SIMULTANEOUSLY with the primary — zero wait for the
                // primary's broker RTT. Orphan protection lives in the report
                // handler: one leg filled + sibling rejected = the filled leg
                // is reverted immediately.
                if (pair_entry) {
                    OrderRequest m{};
                    m.venue_id = twin->trade_venue;
                    m.side = sig->side == Side::Buy ? Side::Sell : Side::Buy;
                    m.qty        = sig->qty;
                    m.type       = OrderType::Market;
                    m.tif        = TimeInForce::FOK;
                    m.created_ns = now_ns();
                    std::strncpy(m.symbol, (twin->wire_symbol.empty()
                                                ? sig->symbol
                                                : twin->wire_symbol)
                                               .c_str(),
                                 sizeof(m.symbol) - 1);
                    const auto mid = send_tracked(m, twin);
                    hedge_pairs.push_back(
                        {primary_id, mid, eng, twin, false, false,
                         false, false});
                    hedge_pairs.back().entry_gap = pair_gap;
                    // A failed mirror dispatch is already terminal, not
                    // "pending forever": when the primary fills, the orphan
                    // branch will close it immediately.
                    if (mid == 0) hedge_pairs.back().mir_done = true;
                    if (mid != 0) {
                        bind_order(mid, twin);
                        order_edge[mid] = sig_edge_pts;
                        twin->keeper.register_order(mid, /*is_exit=*/false,
                                                    m.side, m.qty, 0);
                        std::printf("MIRROR sent [%s] %s %s id=%llu (parallel)\n",
                                    twin->name.c_str(),
                                    m.side == Side::Buy ? "BUY" : "SELL",
                                    lots_to_string(m.qty).c_str(),
                                    static_cast<unsigned long long>(mid));
                                    ui_audit(hft::UiAudit_Mirror, twin->name, "mirror dispatched (parallel)");
                    } else {
                        std::printf("WARN  [%s] mirror dispatch FAILED — orphan machinery armed\n",
                                    twin->name.c_str());
                    }
                }
            }
        }
    }

    stop.store(true, std::memory_order_relaxed);
    feed.join();
    hft::save_venue_stats(cfg.venue_stats_path, venue_stats);

    // S3: persist the final lifecycle state of every tab.
    if (cfg.preset_autosave && !cfg.preset_dir.empty()) {
        for (const auto& eost : engines) {
            if (eost->instance == nullptr) continue;
            const std::string path =
                eost->instance->preset_path().empty()
                    ? hft::instance_preset_path(cfg.preset_dir, eost->name)
                    : eost->instance->preset_path();
            std::string save_error;
            if (!eost->instance->preset().save_file(path, &save_error))
                std::puts(("WARN  preset " + path +
                           " not saved at shutdown: " + save_error).c_str());
        }
    }

    std::printf("\n--- session stats ---\n");
    std::printf("ticks    : pushed=%llu dropped=%llu popped=%llu\n",
                static_cast<unsigned long long>(buffer.pushed()),
                static_cast<unsigned long long>(buffer.dropped()),
                static_cast<unsigned long long>(ticks_popped));
    std::printf("feed     : latency avg=%.1fms max=%.1fms (n=%llu)\n",
                lat_n ? (static_cast<double>(lat_sum) / lat_n) / 1e6 : 0.0,
                static_cast<double>(lat_max) / 1e6,
                static_cast<unsigned long long>(lat_n));
    std::uint64_t risk_acc = 0, risk_rej = 0;
    for (const auto& e : engines) {
        risk_acc += e->risk.accepted();
        risk_rej += e->risk.rejected();
    }
    std::printf("risk     : accepted=%llu rejected=%llu\n",
                static_cast<unsigned long long>(risk_acc),
                static_cast<unsigned long long>(risk_rej));
    for (const auto& e : engines) {
        std::printf("engine %-12s: orders=%llu closes=%llu | pos=%s realized=$%.2f "
                    "| fills=%llu rejects=%llu unmatched=%llu\n",
                    e->name.c_str(),
                    static_cast<unsigned long long>(e->orders_sent),
                    static_cast<unsigned long long>(e->closes),
                    lots_to_string(e->keeper.net_lots()).c_str(),
                    e->keeper.realized_pnl(),
                    static_cast<unsigned long long>(e->keeper.fills()),
                    static_cast<unsigned long long>(e->keeper.rejects()),
                    static_cast<unsigned long long>(e->keeper.unmatched()));
    }
    return 0;
}
