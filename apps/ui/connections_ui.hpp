#pragma once
// Connections UI: named MT5/MT4/cTrade profiles, DPAPI at rest, and a
// supervised hft_mvp launch. This module owns no bridge layout; it only starts
// a separate engine process and persists UI-only preferences.

#include "hft/ui_bridge.hpp"
#include "hft/ui_meta.hpp"
#include "hft/ui_symbols.hpp"

#include <cstdint>
#include <map>
#include <string>

namespace hft::ui {

// Effective strategy/risk values for one canonical config symbol.
struct SymbolBaseline {
    double      min_gap_points = 50.0;
    double      max_spread_points = 150.0;
    double      lot = 0.01;
    double      risk_max_position = 0.1;
    double      risk_max_notional = 0.0;
    std::string exit_mode = "combined_gap";
    double      combined_target_points = 50.0;
    double      leg_tp_points = 150.0;
    double      leg_sl_points = 600.0;
    // One-leg tpsl exit bracket for this symbol (engine reads <SYM>.tp_points/
    // <SYM>.sl_points, defaulting to the global config values).
    double      tp_points = 150.0;
    double      sl_points = 600.0;
    // P2: remaining engine-accepted per-symbol overrides. These are already in
    // the engine allow-list; the UI now surfaces and writes them too.
    double      commission_points = 0.0;
    int         signal_mode = 0;              // 0 = mid/mid (default), 1 = tradable bid/ask
    double      min_hold_sec = 0.0;
    double      random_close_from_sec = 0.0;
    double      random_close_to_sec = 0.0;
    double      pair_confirm_ms = 0.0;
    double      pair_tp_money = 0.0;
    double      pair_sl_money = 0.0;
    // P3: behavior knobs (engine-accepted per-symbol overrides).
    double      exit_dev_points = 5.0;
    int         window = 32;                   // strategy lookback
    int         pair_slots = 1;                // grid pairs (1..8)
    std::string entry_order_type = "market";   // market|limit|stop|postonly
    double      entry_limit_offset_points = 0.0;
    // E1: A3/A4 exit knobs (engine reads <SYM>.*, fallback to global cfg.*).
    bool        use_close_gap = false;
    double      close_gap_points = 0.0;
    double      close_gap_start_delay_ms = 0.0;
    double      exit_gap_widen_points = 0.0;   // OneLeg gap-based SL (0=off)
    // Momentum model (OneLeg): entry impulse / exit reversal, points.
    double      momentum_entry_points = 0.0;
    double      momentum_exit_points = 0.0;
    int         momentum_window_ms = 1000;
    // OneLeg gap-engine momentum filters (O(1), raise signal quality).
    double      min_gap_fast_points = 0.0;  // fast must move >= N pt (0=off)
    int         gap_fast_ticks = 3;         // lookback ticks for MinGapFast
    double      min_fast_coef = 0.0;        // fast share of gap move (0=off)
    std::string tp_sl_anchor = "entry";        // entry|signal
    int         persist_prints = 3;             // leadlag_persistence
    int         persist_window_ms = 250;
    int         quote_max_age_ms = 250;
    double      slippage_buffer_points = 5.0;
    double      lead_decay_points = 10.0;
    // S8/A1/A2/A4/S10 exit protection. Historically engine-global; now
    // per-symbol so OneLeg and TwoLeg can be configured independently.
    bool        broker_tp_sl_enabled = false;
    double      broker_tp_pad_points = 0.0;
    double      broker_sl_pad_points = 0.0;
    double      breakeven_points = 0.0;
    double      trailing_points = 0.0;
    double      trailing_step_points = 1.0;
    int         protect_throttle_ms = 250;
    bool        smart_close_enabled = false;
    double      smart_close_slippage_pct = 80.0;
    bool        smart_close_adjust_tpsl = true;
    int         close_after_sec = 0;
    bool        use_exit_spread_gate = false;
    bool        protect_sl_from_hold = true;
    // Adaptive spread-spike guard (scale-free ratio vs rolling average spread).
    // 0 = off. Entry 3x / exit 5x by default (engine defaults).
    double      max_fast_spread_ratio = 3.0;
    double      max_slow_spread_ratio = 3.0;
    double      exit_max_fast_spread_ratio = 5.0;
    double      exit_max_slow_spread_ratio = 5.0;
    // Read-only: the configured engine type(s) for this symbol (the
    // "<SYM>.engines" value, e.g. "momentum" / "ml_alpha"). Strategy TYPE is
    // config-only (never written to the override file), so the UI only shows it.
    std::string engines;
};

struct StrategyBaseline {
    bool        enabled = true;  // write the override and pass it at START
    bool        loaded = false;
    bool        leadlag_persistence_enabled = false;
    double      risk_max_daily_loss = 500.0;
    double      risk_max_position = 0.1;
    int         risk_max_orders_per_hour = 100;
    int         risk_min_order_spacing_sec = 120;
    int         risk_max_open_positions = 2;
    double      risk_max_spread_slow_points = 20.0;
    double      risk_max_notional = 0.0;
    std::string source_config;   // absolute config these values came from
    std::string error;           // last load/validation error (display only)
    std::string symbol;          // selected strategy symbol (UI focus)
    // Per-symbol values keyed by canonical symbol. P0 populates only the
    // selected symbol; P1 fills every configured symbol.
    std::map<std::string, SymbolBaseline> symbols;
    // P4 source badges: pristine values as loaded from config, and whether a
    // symbol's max_spread_points inherited the risk_limits default (so the UI
    // can label each field cfg / risk / override).
    std::map<std::string, SymbolBaseline> loaded_values;
    std::map<std::string, bool> max_spread_from_risk;
    // P4 restart banner: fingerprint of the values last written at START. While
    // the live engine runs, the editor is read-only and edits are pending until
    // the next START rewrites strategy_override.ini.
    std::string applied_fingerprint;
};

struct ConnectionsPrefs {
    int         strategy = 0; // 0 OneLeg, 1 TwoLeg
    // Leg A/B execution account. The *profile* fields hold the saved profile
    // name; exec_kind_* selects which store it comes from (0 MT5, 1 MT4).
    int         exec_kind_a = 0;
    int         exec_kind_b = 0;
    std::string mt5_profile_a;
    std::string mt5_profile_b;
    std::string mt4_profile_a;
    std::string mt4_profile_b;
    std::string ctrade_profile;
    // Canonical strategy symbol (a config `symbols` entry; "" = first entry)
    // and the broker-native wire symbol per leg ("" = canonical).
    std::string symbol;
    std::string wire_a;
    std::string wire_b;
    // Last canonical symbol the wire fields were shown for. UI-only state:
    // changing the strategy symbol clears A/B so an old venue name cannot
    // silently remap the new instrument.
    std::string wire_base_symbol;
    std::string engine_cfg_one = "config/cfix_multiasset_live.json";
    std::string engine_cfg_two = "config/twoleg_multi_live.json";
    bool        dirty = false;
    StrategyBaseline baseline;
};

// Draws the Connections tab (account/profile management only). `live` means a
// v2 snapshot is present; `meta_fresh` means optional engine metadata is current.
void draw_connections_tab(const UiSnapshot& snapshot,
                          const UiMetaBlob& meta, bool live,
                          bool meta_fresh, bool has_meta, bool observer,
                          bool can_control, std::uint64_t ui_now,
                          ConnectionsPrefs& prefs);

// Draws the standalone Strategy Trading tab: OneLeg/TwoLeg submenus, strategy
// symbol + per-leg wire symbol, START and STOP TRADING.
// `symbols` is the additive live Market Watch snapshot per executor venue. A
// missing/stale blob is not an error: the panel then offers the config symbol
// list and says the terminal list is unavailable rather than inventing names.
void draw_strategy_tab(const UiSnapshot& snapshot, const UiMetaBlob& meta,
                       const hft::UiSymbolsBlob& symbols,
                       bool symbols_fresh, bool live, bool meta_fresh,
                       bool has_meta, bool observer, bool can_control,
                       hft::UiControls* controls, std::uint64_t ui_now,
                       ConnectionsPrefs& prefs);

void close_engine_child();

} // namespace hft::ui
