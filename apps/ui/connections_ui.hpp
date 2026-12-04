#pragma once
// Connections UI: named MT5/MT4/cTrade profiles, DPAPI at rest, and a
// supervised hft_mvp launch. This module owns no bridge layout; it only starts
// a separate engine process and persists UI-only preferences.

#include "hft/ui_bridge.hpp"
#include "hft/ui_meta.hpp"
#include "hft/ui_symbols.hpp"

#include <cstdint>
#include <string>

namespace hft::ui {

struct StrategyBaseline {
    bool        enabled = true;  // write the override and pass it at START
    bool        loaded = false;
    std::string source_config;   // absolute config these values came from
    std::string error;           // last load/validation error (display only)
    std::string symbol;          // selected strategy symbol
    double      min_gap_points = 50.0;
    double      max_spread_points = 150.0;
    double      lot = 0.01;
    std::string exit_mode = "combined_gap";
    double      combined_target_points = 50.0;
    double      leg_tp_points = 150.0;
    double      leg_sl_points = 600.0;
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
