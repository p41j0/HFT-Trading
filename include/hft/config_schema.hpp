#pragma once
// Central config key registry (Poin 1, step 1a).
//
// The config is a flat JSON of string keys read ad-hoc across config.cpp and
// main.cpp. That made "which keys are real?" invisible and let a typo or a
// removed key silently do nothing. This registry is the single place that
// declares the set of *known* keys:
//   - TOP-LEVEL keys (read once by load_app_config / wiring in main.cpp),
//   - PER-SYMBOL suffixes (read as "<SYM>.<suffix>"),
//   - STRUCTURED prefixes ("provider.<id>.<field>" etc.) that are open-ended.
//
// It is used to LINT a config: any key that is neither a known top-level key,
// a "<SYM>.<known suffix>", nor under an allowed structured prefix is flagged
// as unknown. This does not change how values are read (behaviour-preserving);
// it only makes drift/typos visible.

#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace hft {

// Read once at load time by src/config/config.cpp.
inline constexpr std::string_view kTopLevelKeys[] = {
    "mode", "fast_venue_id", "fast_venue_name", "fast_replay_path",
    "fast_udp_port", "fast_udp_group", "fast_venues", "signal_venues",
    "providers", "preset_dir", "preset_autoload", "preset_autosave",
    "leadlag_persistence_enabled", "max_instances", "dpdk_port",
    "dpdk_eal_args", "slow_venue_id",
    "slow_venue_name", "slow_replay_path", "slow_udp_port", "slow_udp_group",
    "slow_tcp_port", "ea_port", "ea_port_b", "legb_venue_id",
    "legb_venue_name", "legb_tcp_port", "extra_feed_ports", "extra_ea_ports",
    "fanout_ea_ports", "fanout_multipliers", "symbols", "symbol", "strategy",
    "point", "lot", "min_gap_points", "max_spread_points",
    "max_spread_slow_points", "tp_points", "sl_points", "min_hold_sec",
    "min_order_time_sec", "min_order_spacing_sec", "startup_cooldown_sec",
    "stale_limit_sec", "max_runtime_sec", "close_after_sec",
    "random_close_from_sec", "random_close_to_sec", "ntrades",
    "max_open_positions", "max_daily_loss", "max_drawdown_pct", "max_margin",
    "max_notional", "max_orders_per_hour", "max_position_per_symbol",
    "account_equity", "account_leverage", "volume_risk_pct",
    "volume_min_lots", "volume_max_lots", "volume_step_lots",
    "volume_equity_divider", "equity_divider", "breakeven_points",
    "trailing_points", "trailing_step_points", "broker_tp_pad_points",
    "broker_sl_pad_points", "broker_tp_sl_enabled", "commission_points",
    "signal_mode", "max_vol_points", "use_microprice", "sor_enabled",
    "sor_venues", "sor_latency_penalty_points", "sor_split_tolerance_points",
    "report_rate_limit_per_sec", "exec_probe_enabled", "exec_guard_enabled",
    "exec_guard_threshold_ms", "exec_guard_max_total",
    "exec_guard_max_consecutive", "slip_guard_enabled", "slip_guard_points",
    "slip_guard_max_total", "slip_guard_max_consecutive",
    // exec probe (metrics) knobs read by the engine
    "exec_probe_port", "exec_probe_symbol", "exec_probe_lot",
    "exec_probe_threshold_ms", "exec_probe_period_sec", "exec_probe_timeout_ms",
    "exec_probe_magic", "metrics_port",
    // session DD latch
    "session_initial_balance_pt", "session_max_drawdown_pct",
    "smart_close_enabled", "smart_close_slippage_pct",
    "smart_close_adjust_tpsl", "protect_sl_from_hold", "use_exit_spread_gate",
    "tp_sl_anchor", "use_close_gap", "close_gap_points",
    "close_gap_start_delay_ms", "ou_theta", "entry_order_type",
    "entry_limit_offset_points", "exit_mode", "order_venue",
    "emergency_reconciler_sec", "emergency_resume_sec", "max_clock_offset_ms",
    "protect_throttle_ms", "fix_gap_timeout_ms", "algo_execution",
    "algo_interval_ms", "algo_slices", "algo_min_qty_micro",
    // hftfeed / cfix / ctrader / orderfix endpoints
    "hftfeed_host", "hftfeed_port", "hftfeed_ssl", "hftfeed_tls",
    "hftfeed_username", "hftfeed_sender_comp_id", "hftfeed_symbol_key",
    "cfix_host", "cfix_quote_port", "cfix_quote_ssl", "cfix_quote_tls",
    "cfix_trade_port", "cfix_trade_ssl", "cfix_trade_tls",
    "cfix_sender_comp_id", "cfix_target_comp_id", "cfix_sender_sub_id",
    "cfix_username", "cfix_security_list", "cfix_chunk", "cfix_discover",
    "cfix_symbol", "ctrader_host", "ctrader_port", "ctrader_client_id",
    "ctrader_account_id", "ctrader_symbol_id", "orderfix_host",
    "orderfix_port", "orderfix_ssl", "orderfix_tls", "orderfix_username",
    "orderfix_sender_comp_id",
    // persistence / tracing / compliance / journal
    "persist_ticks", "persist_encrypt", "ticks_dir", "ticks_key_path",
    "trace_enabled", "trace_dir", "trace_quotes_csv", "trace_feed_window_ms",
    "journal_orders_path", "venue_stats_path", "heartbeat_path",
    "compliance_path", "compliance_retention_days", "compliance_anchor_every",
    "compliance_anchor_path", "compliance_anchor_public_key", "fix_log_enabled",
    "fix_log_dir",
    // schedule
    "schedule_enabled", "schedule_timezone", "schedule_start_utc",
    "schedule_end_utc", "schedule_days", "schedule_close_all",
    "schedule_profiles", "schedule_holidays", "schedule_news_blackouts",
    // discovery hints / symbol mapping
    "symbol_map", "symbol_suffixes", "venue_contract_sizes",
    // per-symbol strategy knobs that are also valid top-level defaults
    "combined_target_points", "leg_tp_points", "leg_sl_points",
    "pair_slots", "pair_confirm_ms", "pair_tp_money", "pair_sl_money",
    "pair_slot_wait_ms", "pair_slot_dd_points", "window", "exit_dev_points",
    "hedge_mirror",
};

// Suffixes valid under "<SYM>.<suffix>".
inline constexpr std::string_view kPerSymbolSuffixes[] = {
    "point", "contract_size", "engines", "engine_venues", "venue_contract_sizes",
    "max_spread_points", "min_gap_points", "lot", "tp_points", "sl_points",
    "combined_target_points", "leg_tp_points", "leg_sl_points", "exit_mode",
    "hedge_mirror", "pair_slots", "pair_confirm_ms", "pair_tp_money",
    "pair_sl_money", "pair_slot_wait_ms", "pair_slot_dd_points", "window",
    "exit_dev_points", "entry_dev_points", "band_points", "min_div_points",
    "confirm_ticks", "imbalance_threshold", "ml_model", "momentum_position_aware",
    "ml_gap_horizon_ticks", "ml_gap_label_points", "kalman_q", "kalman_r",
    "ml_gate_model",
    "commission_points", "signal_mode", "min_hold_sec",
    "random_close_from_sec", "random_close_to_sec", "exit_dev_points",
    "use_close_gap", "close_gap_points", "close_gap_start_delay_ms",
    "exit_gap_widen_points", "momentum_entry_points", "momentum_exit_points",
    "momentum_window_ms", "persist_prints", "persist_window_ms",
    "quote_max_age_ms", "slippage_buffer_points", "lead_decay_points",
    "close_after_sec",
    "ou_theta",
    "tp_sl_anchor", "entry_order_type", "entry_limit_offset_points",
    "exec_guard_enabled", "exec_guard_threshold_ms", "exec_guard_max_total",
    "exec_guard_max_consecutive", "slip_guard_enabled", "slip_guard_points",
    "slip_guard_max_total", "slip_guard_max_consecutive",
    "session_initial_balance_pt", "session_max_drawdown_pct",
    "hidden_release_ms", "multileg_venues", "multileg_multipliers",
    "multileg_confirm_ms",
};

// Open-ended structured prefixes: any key starting with one of these is allowed
// ("provider.<id>.<field>", "schedule.profile.<name>", ...).
inline constexpr std::string_view kStructuredPrefixes[] = {
    "provider.", "schedule_profile.", "news_blackout.", "holiday.",
    // Gap engine keys are read by load_gap_engine_config() as the open-ended
    // "gap_<name>" family (global and <SYM>.gap_<name>); the schema cannot
    // enumerate them individually, so treat the whole family as structured.
    "gap_",
};

// --- typed scalar specs (Poin 1, step 1c) -----------------------------------
// Central bounds/enums for the scalar top-level fields whose ad-hoc range checks
// are scattered through main.cpp. Values with no entry here are only
// type-parsed, not range-checked, by this pass (the existing per-field logic
// still applies). The schema is the single place new scalars should declare
// their range/enum so engine and UI agree.
enum class CfgFieldType { Number, Integer, Enum };

struct CfgScalarSpec {
    const char*       name;
    CfgFieldType      type;
    double            min_value;   // Number/Integer
    double            max_value;   // Number/Integer
    const char* const* enum_values; // Enum
    std::size_t       enum_count;  // Enum
};

inline constexpr const char* kTpSlAnchorVals[] = {"entry", "signal"};
inline constexpr const char* kEntryOrderTypeVals[] = {
    "market", "limit", "stop", "postonly"};
inline constexpr const char* kExitModeVals[] = {"combined_gap", "at_mean",
                                                "tpsl", "momentum"};

inline constexpr CfgScalarSpec kScalarSpecs[] = {
    {"emergency_reconciler_sec", CfgFieldType::Number, 0.0, 3600.0, nullptr, 0},
    {"emergency_resume_sec", CfgFieldType::Number, 0.0, 3600.0, nullptr, 0},
    {"smart_close_slippage_pct", CfgFieldType::Number, 1.0, 100.0, nullptr, 0},
    {"broker_tp_pad_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"broker_sl_pad_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"breakeven_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"trailing_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"trailing_step_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"protect_throttle_ms", CfgFieldType::Integer, 50.0, 5000.0, nullptr, 0},
    {"volume_risk_pct", CfgFieldType::Number, 0.0, 100.0, nullptr, 0},
    {"volume_equity_divider", CfgFieldType::Number, 0.0, 1e12, nullptr, 0},
    {"ntrades", CfgFieldType::Integer, 1.0, 20.0, nullptr, 0},
    {"max_instances", CfgFieldType::Integer, 1.0, 32.0, nullptr, 0},
    {"close_gap_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"close_gap_start_delay_ms", CfgFieldType::Integer, 0.0, 600000.0, nullptr,
     0},
    {"ou_theta", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"tp_sl_anchor", CfgFieldType::Enum, 0, 0, kTpSlAnchorVals, 2},
    {"entry_order_type", CfgFieldType::Enum, 0, 0, kEntryOrderTypeVals, 4},
    {"exit_mode", CfgFieldType::Enum, 0, 0, kExitModeVals, 4},
    {"tp_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"sl_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"min_gap_points", CfgFieldType::Number, 0.0, 1e18, nullptr, 0},
    {"max_spread_points", CfgFieldType::Number, 0.0, 1e6, nullptr, 0},
    {"lot", CfgFieldType::Number, 0.0, 10.0, nullptr, 0},
    {"report_rate_limit_per_sec", CfgFieldType::Integer, 0.0, 1e6, nullptr, 0},
    {"min_order_spacing_sec", CfgFieldType::Integer, 0.0, 86400.0, nullptr, 0},
    {"startup_cooldown_sec", CfgFieldType::Integer, 0.0, 86400.0, nullptr, 0},
    {"stale_limit_sec", CfgFieldType::Number, 0.0, 1e18, nullptr, 0},
    {"max_runtime_sec", CfgFieldType::Integer, 0.0, 1e9, nullptr, 0},
};

// A single validation finding.
struct CfgViolation {
    std::string key;
    std::string message;
};

inline std::vector<std::string> cfg_symbol_names(std::string_view symbols_csv) {
    std::vector<std::string> out;
    std::size_t s = 0;
    while (s <= symbols_csv.size()) {
        std::size_t c = symbols_csv.find(',', s);
        if (c == std::string_view::npos) c = symbols_csv.size();
        std::string_view t = symbols_csv.substr(s, c - s);
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t'))
            t.remove_prefix(1);
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t'))
            t.remove_suffix(1);
        if (!t.empty()) out.emplace_back(t);
        if (c == symbols_csv.size()) break;
        s = c + 1;
    }
    return out;
}

// Classify a config key:
//   top-level known / per-symbol known (<SYM>.<suffix>) / structured prefix /
//   unknown.
enum class CfgKeyKind { TopLevel, PerSymbol, Structured, Unknown };

inline CfgKeyKind classify_cfg_key(std::string_view key,
                                   const std::vector<std::string>& symbols) {
    for (const auto t : kTopLevelKeys)
        if (key == t) return CfgKeyKind::TopLevel;
    for (const auto p : kStructuredPrefixes)
        if (key.size() > p.size() && key.substr(0, p.size()) == p)
            return CfgKeyKind::Structured;
    for (const auto& sym : symbols) {
        if (key.size() <= sym.size() + 1) continue;
        if (key.substr(0, sym.size()) != sym) continue;
        if (key[sym.size()] != '.') continue;
        const std::string_view suffix = key.substr(sym.size() + 1);
        for (const auto s : kPerSymbolSuffixes)
            if (suffix == s) return CfgKeyKind::PerSymbol;
        // <SYM>.gap_<name>: the per-symbol gap-engine family is open-ended
        // (read by load_gap_engine_config with the "<SYM>." prefix).
        if (suffix.size() > 4 && suffix.substr(0, 4) == "gap_")
            return CfgKeyKind::PerSymbol;
    }
    return CfgKeyKind::Unknown;
}

// Validate the scalar top-level fields that have a spec: parse the raw JSON
// value and check its range/enum. Returns one violation per offending key (only
// keys actually present in the raw text). This centralises the bounds that were
// previously scattered ad-hoc; it complements (does not replace) cross-field
// and per-symbol checks.
inline std::vector<CfgViolation> validate_cfg_scalars(std::string_view raw) {
    std::vector<CfgViolation> out;
    const auto find_value = [&](std::string_view key) -> std::string_view {
        const std::string pat = "\"" + std::string(key) + "\"";
        const std::size_t k = raw.find(pat);
        if (k == std::string_view::npos) return {};
        std::size_t v = k + pat.size();
        while (v < raw.size() &&
               (raw[v] == ' ' || raw[v] == '\t' || raw[v] == '\n' ||
                raw[v] == '\r'))
            ++v;
        if (v >= raw.size() || raw[v] != ':') return {};
        ++v;
        while (v < raw.size() &&
               (raw[v] == ' ' || raw[v] == '\t' || raw[v] == '\n' ||
                raw[v] == '\r'))
            ++v;
        if (v >= raw.size()) return {};
        if (raw[v] == '"') { // string
            const std::size_t e = raw.find('"', v + 1);
            if (e == std::string_view::npos) return {};
            return raw.substr(v + 1, e - v - 1);
        }
        std::size_t e = v;
        while (e < raw.size() && raw[e] != ',' && raw[e] != '}' &&
               raw[e] != '\n' && raw[e] != '\r')
            ++e;
        std::string_view tok = raw.substr(v, e - v);
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t'))
            tok.remove_suffix(1);
        return tok;
    };
    for (const auto& spec : kScalarSpecs) {
        const std::string_view val = find_value(spec.name);
        if (val.empty()) continue; // key absent -> defaults apply
        if (spec.type == CfgFieldType::Enum) {
            bool ok = false;
            for (std::size_t i = 0; i < spec.enum_count; ++i)
                if (val == spec.enum_values[i]) { ok = true; break; }
            if (!ok)
                out.push_back({spec.name, "not an allowed value"});
            continue;
        }
        // numeric
        std::string tmp(val);
        char* end = nullptr;
        const double d = std::strtod(tmp.c_str(), &end);
        if (end == tmp.c_str() || *end != '\0' || !std::isfinite(d)) {
            out.push_back({spec.name, "not a finite number"});
            continue;
        }
        if (spec.type == CfgFieldType::Integer && d != std::floor(d)) {
            out.push_back({spec.name, "must be an integer"});
            continue;
        }
        if (d < spec.min_value || d > spec.max_value)
            out.push_back({spec.name, "out of range"});
    }
    return out;
}

} // namespace hft
