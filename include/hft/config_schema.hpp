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
    "max_instances", "dpdk_port", "dpdk_eal_args", "slow_venue_id",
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
    "close_gap_start_delay_ms", "entry_order_type",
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
    "commission_points", "signal_mode", "min_hold_sec",
    "random_close_from_sec", "random_close_to_sec", "exit_dev_points",
    "use_close_gap", "close_gap_points", "close_gap_start_delay_ms",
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
};

// The canonical symbols list from `symbols` (CSV), used to recognise
// "<SYM>.<suffix>" keys. Only these base names count as per-symbol prefixes.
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
    }
    return CfgKeyKind::Unknown;
}

} // namespace hft
