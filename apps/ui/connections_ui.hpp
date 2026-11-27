#pragma once
// Connections UI: named MT5/cTrade profiles, DPAPI at rest, and a supervised
// hft_mvp launch. This module owns no bridge layout; it only starts a separate
// engine process and persists UI-only preferences.

#include "hft/ui_bridge.hpp"
#include "hft/ui_meta.hpp"

#include <cstdint>
#include <string>

namespace hft::ui {

struct StrategyBaseline {
    bool        enabled = true;  // write the override and pass it at START
    bool        loaded = false;
    std::string source_config;   // absolute config these values came from
    std::string error;           // last load/validation error (display only)
    std::string symbol;          // first symbol in the selected config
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
    std::string mt5_profile_a;
    std::string mt5_profile_b;
    std::string ctrade_profile;
    std::string engine_cfg_one = "config/oneleg_xauusd.json";
    std::string engine_cfg_two = "config/twoleg_live.json";
    bool        dirty = false;
    StrategyBaseline baseline;
};

// Draws the Connections tab. `live` means a v2 snapshot is present;
// `meta_fresh` means the optional engine metadata is current.
void draw_connections_tab(const UiSnapshot& snapshot,
                          const UiMetaBlob& meta, bool live,
                          bool meta_fresh, bool has_meta, bool observer,
                          bool can_control, std::uint64_t ui_now,
                          ConnectionsPrefs& prefs);

void close_engine_child();

} // namespace hft::ui
