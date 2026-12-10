#pragma once
// Single source of truth for the per-symbol strategy override contract (M6).
//
// The override file written by the UI at START and validated by the engine must
// agree on which "<SYM>.<field>" keys exist and what values are legal. Keeping
// that list in one place stops the UI writer and the engine validator from
// drifting apart (a key the UI writes but the engine rejects, or vice versa).
//
// Only strategy/risk thresholds live here. Structural facts (point,
// contract_size, hedge_mirror, multileg_*, ports, credentials) are deliberately
// NOT overrideable and stay in the config file.

#include <cstddef>
#include <string_view>

namespace hft {

enum class OverrideKind { Number, Enum };

struct OverrideField {
    const char*          name;
    OverrideKind         kind;
    double               min_value;    // Number only
    double               max_value;    // Number only
    bool                 integer;      // Number only: value must be integral
    const char* const*   enum_values;  // Enum only
    std::size_t          enum_count;   // Enum only
};

inline constexpr const char* kExitModeValues[] = {
    "combined_gap", "at_mean", "tpsl", "momentum"};
inline constexpr const char* kEntryOrderTypeValues[] = {
    "market", "limit", "stop", "postonly"};
inline constexpr const char* kTpSlAnchorValues[] = {"entry", "signal"};

// The complete allow-list. Order is irrelevant; membership and bounds are the
// contract.
inline constexpr OverrideField kOverrideFields[] = {
    {"min_gap_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"max_spread_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"lot", OverrideKind::Number, 0.0, 10.0, false, nullptr, 0},
    {"combined_target_points", OverrideKind::Number, 0.0, 1e6, false, nullptr,
     0},
    {"leg_tp_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"leg_sl_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"tp_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"sl_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"pair_confirm_ms", OverrideKind::Number, 0.0, 600000.0, false, nullptr, 0},
    {"pair_tp_money", OverrideKind::Number, 0.0, 1e12, false, nullptr, 0},
    {"pair_sl_money", OverrideKind::Number, 0.0, 1e12, false, nullptr, 0},
    {"min_hold_sec", OverrideKind::Number, 0.0, 86400.0, false, nullptr, 0},
    {"random_close_from_sec", OverrideKind::Number, 0.0, 86400.0, false,
     nullptr, 0},
    {"random_close_to_sec", OverrideKind::Number, 0.0, 86400.0, false, nullptr,
     0},
    {"signal_mode", OverrideKind::Number, 0.0, 1.0, true, nullptr, 0},
    {"commission_points", OverrideKind::Number, 0.0, 1e5, false, nullptr, 0},
    {"persist_prints", OverrideKind::Number, 1.0, 20.0, true, nullptr, 0},
    {"persist_window_ms", OverrideKind::Number, 50.0, 5000.0, true, nullptr, 0},
    {"quote_max_age_ms", OverrideKind::Number, 10.0, 5000.0, true, nullptr, 0},
    {"slippage_buffer_points", OverrideKind::Number, 0.0, 10000.0, false,
     nullptr, 0},
    {"lead_decay_points", OverrideKind::Number, 0.0, 100000.0, false, nullptr,
     0},
    {"exit_dev_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"window", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"pair_slots", OverrideKind::Number, 1.0, 8.0, true, nullptr, 0},
    {"entry_limit_offset_points", OverrideKind::Number, 0.0, 1e6, false,
     nullptr, 0},
    {"exit_mode", OverrideKind::Enum, 0.0, 0.0, false, kExitModeValues, 4},
    {"entry_order_type", OverrideKind::Enum, 0.0, 0.0, false,
     kEntryOrderTypeValues, 4},
    // E1: A3/A4 exit knobs, now per symbol (fallback to global cfg.*).
    {"use_close_gap", OverrideKind::Number, 0.0, 1.0, true, nullptr, 0},
    {"close_gap_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"close_gap_start_delay_ms", OverrideKind::Number, 0.0, 600000.0, false,
     nullptr, 0},
    {"exit_gap_widen_points", OverrideKind::Number, 0.0, 1e6, false, nullptr,
     0},
    {"momentum_entry_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"momentum_exit_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"momentum_window_ms", OverrideKind::Number, 0.0, 600000.0, true, nullptr,
     0},
    {"tp_sl_anchor", OverrideKind::Enum, 0.0, 0.0, false, kTpSlAnchorValues, 2},
    // Adaptive spread-spike guard (ratio to rolling average spread; 0 = off).
    // NOTE: the override suffix includes the "gap_" prefix because the engine
    // reads <SYM>.gap_max_fast_spread_ratio etc. via load_gap_engine_config.
    {"gap_max_fast_spread_ratio", OverrideKind::Number, 0.0, 1000.0, false,
     nullptr, 0},
    {"gap_max_slow_spread_ratio", OverrideKind::Number, 0.0, 1000.0, false,
     nullptr, 0},
    {"gap_exit_max_fast_spread_ratio", OverrideKind::Number, 0.0, 1000.0,
     false, nullptr, 0},
    {"gap_exit_max_slow_spread_ratio", OverrideKind::Number, 0.0, 1000.0,
     false, nullptr, 0},
    {"gap_min_gap_fast_points", OverrideKind::Number, 0.0, 1e6, false, nullptr,
     0},
    {"gap_fast_ticks", OverrideKind::Number, 1.0, 4000.0, true, nullptr, 0},
    {"gap_min_fast_coef", OverrideKind::Number, 0.0, 1.0, false, nullptr, 0},
    // S8/A1/A2/A4/S10 exit protection. These were engine-global; the UI now
    // writes them per symbol so OneLeg and TwoLeg can differ. Missing keys
    // fall back to the global config value in load_per_symbol_exit_knobs().
    {"broker_tp_sl_enabled", OverrideKind::Number, 0.0, 1.0, true, nullptr, 0},
    {"broker_tp_pad_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"broker_sl_pad_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"breakeven_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"trailing_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"trailing_step_points", OverrideKind::Number, 0.0, 1e6, false, nullptr, 0},
    {"protect_throttle_ms", OverrideKind::Number, 50.0, 5000.0, true, nullptr,
     0},
    {"smart_close_enabled", OverrideKind::Number, 0.0, 1.0, true, nullptr, 0},
    {"smart_close_slippage_pct", OverrideKind::Number, 1.0, 100.0, false,
     nullptr, 0},
    {"smart_close_adjust_tpsl", OverrideKind::Number, 0.0, 1.0, true, nullptr,
     0},
    {"close_after_sec", OverrideKind::Number, 0.0, 86400.0, true, nullptr, 0},
    {"use_exit_spread_gate", OverrideKind::Number, 0.0, 1.0, true, nullptr, 0},
    {"protect_sl_from_hold", OverrideKind::Number, 0.0, 1.0, true, nullptr, 0},
};

inline constexpr std::size_t kOverrideFieldCount =
    sizeof(kOverrideFields) / sizeof(kOverrideFields[0]);

// Returns the spec for `field`, or nullptr when the key is not overrideable.
inline const OverrideField* find_override_field(std::string_view field) noexcept {
    for (std::size_t i = 0; i < kOverrideFieldCount; ++i)
        if (field == kOverrideFields[i].name) return &kOverrideFields[i];
    return nullptr;
}

// True when `value` is one of the field's allowed strings (Enum only).
inline bool override_enum_allowed(const OverrideField& f,
                                  std::string_view value) noexcept {
    if (f.kind != OverrideKind::Enum) return false;
    for (std::size_t i = 0; i < f.enum_count; ++i)
        if (value == f.enum_values[i]) return true;
    return false;
}

// True when the field is known and `value` passes its numeric bounds/integral
// rule (Number only; returns false for Enum or out-of-range values).
inline bool override_number_allowed(const OverrideField& f,
                                    double value) noexcept {
    if (f.kind != OverrideKind::Number) return false;
    if (!(value >= f.min_value) || value > f.max_value) return false;
    if (f.integer && value != static_cast<double>(static_cast<long long>(value)))
        return false;
    return true;
}

} // namespace hft
