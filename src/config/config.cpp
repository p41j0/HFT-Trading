#include "hft/config.hpp"
#include "hft/config_schema.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace hft {
namespace {

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::size_t key_pos(const std::string& s, std::string_view key) {
    const std::string pat = '"' + std::string(key) + '"';
    return s.find(pat);
}

std::string raw_value(const std::string& s, std::size_t pos) {
    const std::size_t colon = s.find(':', pos);
    if (colon == std::string::npos) return {};
    std::size_t v = colon + 1;
    while (v < s.size() && (s[v] == ' ' || s[v] == '\t')) ++v;
    // quoted value: ends at the CLOSING quote (commas are allowed inside —
    // required for multi-item lists like "symbols": "EURUSD,GBPUSD")
    if (v < s.size() && s[v] == '"') {
        const std::size_t close = s.find('"', v + 1);
        if (close != std::string::npos)
            return s.substr(v, close - v + 1);
    }
    std::size_t e = v;
    while (e < s.size() && s[e] != ',' && s[e] != '}' && s[e] != '\n') ++e;
    std::size_t r = e;
    while (r > v && (s[r - 1] == ' ' || s[r - 1] == '\t' || s[r - 1] == '\r')) --r;
    return s.substr(v, r - v);
}

std::string unquote(std::string v) {
    if (!v.empty() && v.front() == '"') v.erase(0, 1);
    if (!v.empty() && v.back() == '"') v.pop_back();
    return v;
}

std::string get_str(const std::string& s, std::string_view key, const std::string& def) {
    const std::size_t p = key_pos(s, key);
    if (p == std::string::npos) return def;
    return unquote(raw_value(s, p));
}

double get_num(const std::string& s, std::string_view key, double def) {
    const std::size_t p = key_pos(s, key);
    if (p == std::string::npos) return def;
    const std::string v = raw_value(s, p);
    if (v.empty() || v == "null") return def;
    try {
        return std::stod(v);
    } catch (...) {
        return def;
    }
}

int get_int(const std::string& s, std::string_view key, int def) {
    return static_cast<int>(get_num(s, key, static_cast<double>(def)));
}

std::uint32_t get_u32(const std::string& s, std::string_view key, std::uint32_t def) {
    const double v = get_num(s, key, static_cast<double>(def));
    return v < 0.0 ? def : static_cast<std::uint32_t>(v);
}

std::uint16_t get_u16(const std::string& s, std::string_view key, std::uint16_t def) {
    const double v = get_num(s, key, static_cast<double>(def));
    return (v < 0.0 || v > 65535.0) ? def : static_cast<std::uint16_t>(v);
}

bool get_bool(const std::string& s, std::string_view key, bool def) {
    const std::size_t p = key_pos(s, key);
    if (p == std::string::npos) return def;
    std::string v = unquote(raw_value(s, p));
    const std::size_t b = v.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return def;
    const std::size_t e = v.find_last_not_of(" \t\r\n");
    v = v.substr(b, e - b + 1);
    for (char& c : v)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (v.empty() || v == "null") return def;
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    // Boolean keys include security switches (TLS, FIX logs). A typo must
    // never silently fall back to the insecure default.
    std::fprintf(stderr,
                 "FATAL config: %.*s must be 1/0 true/false yes/no on/off "
                 "(got '%s')\n",
                 static_cast<int>(key.size()), key.data(), v.c_str());
    std::exit(2);
}

} // namespace

// --- public per-symbol override lookups ---------------------------------------

double lookup_num(const std::string& cfg_text, const std::string& key, double def) {
    return get_num(cfg_text, key, def);
}

std::string lookup_str(const std::string& cfg_text, const std::string& key,
                       const std::string& def) {
    return get_str(cfg_text, key, def);
}

AppConfig load_app_config(const std::string& path, bool* loaded) {
    AppConfig cfg; // defaults
    if (loaded != nullptr) *loaded = false;
    const std::string s = slurp(path);
    if (s.empty()) {
        std::printf("config: %s missing or empty — using defaults\n", path.c_str());
        return cfg;
    }
    if (loaded != nullptr) *loaded = true;
    cfg.raw = s; // kept for per-symbol override lookups

    cfg.mode              = get_str(s, "mode", cfg.mode);
    cfg.fast_venue_id     = get_u32(s, "fast_venue_id", cfg.fast_venue_id);
    cfg.fast_venue_name   = get_str(s, "fast_venue_name", cfg.fast_venue_name);
    cfg.fast_replay_path  = get_str(s, "fast_replay_path", cfg.fast_replay_path);
    cfg.fast_udp_port     = get_u16(s, "fast_udp_port", cfg.fast_udp_port);
    cfg.fast_udp_group    = get_str(s, "fast_udp_group", cfg.fast_udp_group);
    cfg.fast_venues       = get_str(s, "fast_venues", cfg.fast_venues);
    cfg.signal_venues     = get_str(s, "signal_venues", cfg.signal_venues);
    cfg.providers         = get_str(s, "providers", cfg.providers);
    cfg.preset_dir        = get_str(s, "preset_dir", cfg.preset_dir);
    cfg.preset_autoload   = get_bool(s, "preset_autoload", cfg.preset_autoload);
    cfg.preset_autosave   = get_bool(s, "preset_autosave", cfg.preset_autosave);
    cfg.leadlag_persistence_enabled =
        get_bool(s, "leadlag_persistence_enabled",
                 cfg.leadlag_persistence_enabled);
    cfg.max_instances     = get_int(s, "max_instances", cfg.max_instances);
    cfg.dpdk_port         = get_int(s, "dpdk_port", cfg.dpdk_port);
    cfg.dpdk_eal_args     = get_str(s, "dpdk_eal_args", cfg.dpdk_eal_args);
    cfg.slow_venue_id     = get_u32(s, "slow_venue_id", cfg.slow_venue_id);
    cfg.slow_venue_name   = get_str(s, "slow_venue_name", cfg.slow_venue_name);
    cfg.slow_replay_path  = get_str(s, "slow_replay_path", cfg.slow_replay_path);
    cfg.slow_udp_port     = get_u16(s, "slow_udp_port", cfg.slow_udp_port);
    cfg.slow_udp_group    = get_str(s, "slow_udp_group", cfg.slow_udp_group);
    cfg.slow_tcp_port     = get_u16(s, "slow_tcp_port", cfg.slow_tcp_port);
    cfg.ea_port           = get_u16(s, "ea_port", cfg.ea_port);
    cfg.legb_venue_id     = get_u32(s, "legb_venue_id", cfg.legb_venue_id);
    cfg.legb_venue_name   = get_str(s, "legb_venue_name", cfg.legb_venue_name);
    cfg.legb_tcp_port     = get_u16(s, "legb_tcp_port", cfg.legb_tcp_port);
    cfg.ea_port_b         = get_u16(s, "ea_port_b", cfg.ea_port_b);
    cfg.hftfeed_host      = get_str(s, "hftfeed_host", cfg.hftfeed_host);
    cfg.hftfeed_port      = get_u16(s, "hftfeed_port", cfg.hftfeed_port);
    cfg.hftfeed_sender_comp_id =
        get_str(s, "hftfeed_sender_comp_id", cfg.hftfeed_sender_comp_id);
    cfg.hftfeed_username  = get_str(s, "hftfeed_username", cfg.hftfeed_username);
    cfg.hftfeed_symbol_key = get_str(s, "hftfeed_symbol_key", cfg.hftfeed_symbol_key);
    cfg.fix_gap_timeout_ms = get_int(s, "fix_gap_timeout_ms", cfg.fix_gap_timeout_ms);
    cfg.ctrader_host       = get_str(s, "ctrader_host", cfg.ctrader_host);
    cfg.ctrader_port       = get_u16(s, "ctrader_port", cfg.ctrader_port);
    cfg.ctrader_client_id  = get_str(s, "ctrader_client_id", cfg.ctrader_client_id);
    cfg.ctrader_account_id = get_str(s, "ctrader_account_id", cfg.ctrader_account_id);
    cfg.ctrader_symbol_id  = get_str(s, "ctrader_symbol_id", cfg.ctrader_symbol_id);
    cfg.cfix_host          = get_str(s, "cfix_host", cfg.cfix_host);
    cfg.cfix_quote_port    = get_u16(s, "cfix_quote_port", cfg.cfix_quote_port);
    cfg.cfix_trade_port    = get_u16(s, "cfix_trade_port", cfg.cfix_trade_port);
    cfg.cfix_sender_comp_id = get_str(s, "cfix_sender_comp_id", cfg.cfix_sender_comp_id);
    cfg.cfix_target_comp_id = get_str(s, "cfix_target_comp_id", cfg.cfix_target_comp_id);
    cfg.cfix_sender_sub_id = get_str(s, "cfix_sender_sub_id", cfg.cfix_sender_sub_id);
    cfg.cfix_username      = get_str(s, "cfix_username", cfg.cfix_username);
    cfg.cfix_symbol        = get_str(s, "cfix_symbol", cfg.cfix_symbol);
    cfg.cfix_quote_ssl     = get_bool(s, "cfix_quote_ssl", cfg.cfix_quote_ssl);
    cfg.cfix_quote_tls     = get_str(s, "cfix_quote_tls", cfg.cfix_quote_tls);
    cfg.cfix_trade_ssl     = get_bool(s, "cfix_trade_ssl", cfg.cfix_trade_ssl);
    cfg.cfix_trade_tls     = get_str(s, "cfix_trade_tls", cfg.cfix_trade_tls);
    cfg.hftfeed_ssl        = get_bool(s, "hftfeed_ssl", cfg.hftfeed_ssl);
    cfg.hftfeed_tls        = get_str(s, "hftfeed_tls", cfg.hftfeed_tls);
    cfg.orderfix_ssl       = get_bool(s, "orderfix_ssl", cfg.orderfix_ssl);
    cfg.orderfix_tls       = get_str(s, "orderfix_tls", cfg.orderfix_tls);
    cfg.fix_log_enabled    = get_bool(s, "fix_log_enabled", cfg.fix_log_enabled);
    cfg.fix_log_dir        = get_str(s, "fix_log_dir", cfg.fix_log_dir);

    // WP7 cost model + protective guards + holding-time masking (Phase 0).
    cfg.signal_mode       = get_int(s, "signal_mode", cfg.signal_mode);
    cfg.commission_points = get_num(s, "commission_points", cfg.commission_points);
    cfg.exec_guard_enabled =
        get_bool(s, "exec_guard_enabled", cfg.exec_guard_enabled);
    cfg.exec_guard_threshold_ms =
        get_int(s, "exec_guard_threshold_ms", cfg.exec_guard_threshold_ms);
    cfg.exec_guard_max_total =
        get_int(s, "exec_guard_max_total", cfg.exec_guard_max_total);
    cfg.exec_guard_max_consecutive =
        get_int(s, "exec_guard_max_consecutive", cfg.exec_guard_max_consecutive);
    cfg.slip_guard_enabled =
        get_bool(s, "slip_guard_enabled", cfg.slip_guard_enabled);
    cfg.slip_guard_points = get_num(s, "slip_guard_points", cfg.slip_guard_points);
    cfg.slip_guard_max_total =
        get_int(s, "slip_guard_max_total", cfg.slip_guard_max_total);
    cfg.slip_guard_max_consecutive =
        get_int(s, "slip_guard_max_consecutive", cfg.slip_guard_max_consecutive);
    cfg.session_initial_balance_pt = get_num(
        s, "session_initial_balance_pt", cfg.session_initial_balance_pt);
    cfg.session_max_drawdown_pct = get_num(
        s, "session_max_drawdown_pct", cfg.session_max_drawdown_pct);
    cfg.exec_probe_enabled =
        get_bool(s, "exec_probe_enabled", cfg.exec_probe_enabled);
    cfg.exec_probe_port = get_u16(
        s, "exec_probe_port", cfg.exec_probe_port);
    cfg.exec_probe_symbol = get_str(
        s, "exec_probe_symbol", cfg.exec_probe_symbol);
    cfg.exec_probe_lot = get_num(
        s, "exec_probe_lot", cfg.exec_probe_lot);
    cfg.exec_probe_threshold_ms = get_int(
        s, "exec_probe_threshold_ms", cfg.exec_probe_threshold_ms);
    cfg.exec_probe_period_sec = get_num(
        s, "exec_probe_period_sec", cfg.exec_probe_period_sec);
    cfg.exec_probe_timeout_ms = get_num(
        s, "exec_probe_timeout_ms", cfg.exec_probe_timeout_ms);
    cfg.exec_probe_magic = static_cast<std::uint32_t>(get_int(
        s, "exec_probe_magic", static_cast<int>(cfg.exec_probe_magic)));
    cfg.min_hold_sec          = get_num(s, "min_hold_sec", cfg.min_hold_sec);
    cfg.random_close_from_sec = get_num(s, "random_close_from_sec",
                                        cfg.random_close_from_sec);
    cfg.random_close_to_sec   = get_num(s, "random_close_to_sec",
                                        cfg.random_close_to_sec);

    cfg.entry_order_type   = get_str(s, "entry_order_type", cfg.entry_order_type);
    cfg.entry_limit_offset_points = get_num(s, "entry_limit_offset_points",
                                            cfg.entry_limit_offset_points);
    cfg.max_drawdown_pct = get_num(s, "max_drawdown_pct", cfg.max_drawdown_pct);
    cfg.max_vol_points   = get_num(s, "max_vol_points", cfg.max_vol_points);
    cfg.max_notional     = get_num(s, "max_notional", cfg.max_notional);
    cfg.sor_enabled = get_bool(s, "sor_enabled", cfg.sor_enabled);
    cfg.sor_venues = get_str(s, "sor_venues", cfg.sor_venues);
    cfg.sor_split_tolerance_points = get_num(s, "sor_split_tolerance_points",
                                             cfg.sor_split_tolerance_points);
    cfg.sor_latency_penalty_points = get_num(s, "sor_latency_penalty_points",
                                             cfg.sor_latency_penalty_points);
    cfg.extra_ea_ports = get_str(s, "extra_ea_ports", cfg.extra_ea_ports);
    cfg.extra_feed_ports = get_str(s, "extra_feed_ports", cfg.extra_feed_ports);
    cfg.fanout_ea_ports = get_str(s, "fanout_ea_ports", cfg.fanout_ea_ports);
    cfg.fanout_multipliers = get_str(s, "fanout_multipliers", cfg.fanout_multipliers);
    cfg.compliance_path = get_str(s, "compliance_path", cfg.compliance_path);
    cfg.venue_stats_path = get_str(s, "venue_stats_path", cfg.venue_stats_path);
    cfg.compliance_retention_days = get_int(s, "compliance_retention_days",
                                           cfg.compliance_retention_days);
    cfg.compliance_anchor_path = get_str(s, "compliance_anchor_path",
                                         cfg.compliance_anchor_path);
    cfg.compliance_anchor_public_key =
        get_str(s, "compliance_anchor_public_key",
                cfg.compliance_anchor_public_key);
    cfg.compliance_anchor_every = get_int(s, "compliance_anchor_every",
                                         cfg.compliance_anchor_every);
    cfg.report_rate_limit_per_sec = get_int(s, "report_rate_limit_per_sec",
                                            cfg.report_rate_limit_per_sec);
    cfg.max_clock_offset_ms = get_num(s, "max_clock_offset_ms", cfg.max_clock_offset_ms);
    cfg.account_leverage = get_num(s, "account_leverage", cfg.account_leverage);
    cfg.max_margin = get_num(s, "max_margin", cfg.max_margin);
    const std::string sched_enabled =
        get_str(s, "schedule_enabled", "0");
    cfg.schedule = schedule_from_strings_ex(
        sched_enabled == "1" || sched_enabled == "true" ||
            sched_enabled == "yes",
        get_str(s, "schedule_start_utc", ""),
        get_str(s, "schedule_end_utc", ""),
        get_str(s, "schedule_days", "Mon,Tue,Wed,Thu,Fri"),
        get_str(s, "schedule_news_blackouts", ""),
        get_str(s, "schedule_timezone", "UTC"),
        get_str(s, "schedule_holidays", ""));
    if (cfg.schedule.enabled && !cfg.schedule.valid)
        std::printf("config: INVALID schedule settings in %s\n", path.c_str());
    const std::string sched_close =
        get_str(s, "schedule_close_all", "0");
    cfg.schedule_close_all =
        sched_close == "1" || sched_close == "true" ||
        sched_close == "yes" || sched_close == "on";
    cfg.schedule.close_all = cfg.schedule_close_all;

    // S22 named profiles: "schedule_profiles": "asia,london" plus
    // "schedule.asia.start_utc", ".end_utc", ".days", ".enabled",
    // ".timezone", ".holidays", ".news_blackouts", ".close_all".
    cfg.schedule_profiles.clear();
    cfg.schedule_profiles_valid = true;
    const std::string profile_csv =
        get_str(s, "schedule_profiles", "");
    std::string_view profiles = schedule_trim(profile_csv);
    while (!profiles.empty()) {
        const std::size_t comma = profiles.find(',');
        const std::string_view raw =
            comma == std::string_view::npos
                ? profiles
                : profiles.substr(0, comma);
        const std::string_view name = schedule_trim(raw);
        const bool at_end = comma == std::string_view::npos;
        if (!at_end) profiles.remove_prefix(comma + 1);
        else profiles = {};
        if (name.empty()) {
            cfg.schedule_profiles_valid = false;
            break;
        }
        if (!schedule_profile_name_valid(name) ||
            cfg.schedule_profiles.size() >= kScheduleMaxProfiles - 1) {
            cfg.schedule_profiles_valid = false;
            break;
        }
        bool duplicate = false;
        for (const auto& existing : cfg.schedule_profiles)
            if (existing.name == name) duplicate = true;
        if (duplicate) {
            cfg.schedule_profiles_valid = false;
            break;
        }
        const std::string prefix =
            "schedule." + std::string(name) + ".";
        ScheduleProfileConfig profile{};
        profile.name = std::string(name);
        profile.schedule = schedule_from_strings_ex(
            get_bool(s, prefix + "enabled", false),
            get_str(s, prefix + "start_utc", ""),
            get_str(s, prefix + "end_utc", ""),
            get_str(s, prefix + "days", "Mon,Tue,Wed,Thu,Fri"),
            get_str(s, prefix + "news_blackouts", ""),
            get_str(s, prefix + "timezone", "UTC"),
            get_str(s, prefix + "holidays", ""));
        profile.schedule.close_all =
            get_bool(s, prefix + "close_all", false);
        if (!profile.schedule.valid) {
            cfg.schedule_profiles_valid = false;
            break;
        }
        cfg.schedule_profiles.push_back(std::move(profile));
    }
    if (!cfg.schedule_profiles_valid)
        std::printf("config: INVALID schedule_profiles in %s\n",
                    path.c_str());
    cfg.emergency_reconciler_sec =
        get_num(s, "emergency_reconciler_sec", cfg.emergency_reconciler_sec);
    cfg.emergency_resume_sec =
        get_num(s, "emergency_resume_sec", cfg.emergency_resume_sec);
    cfg.smart_close_enabled =
        get_bool(s, "smart_close_enabled", false);
    cfg.smart_close_slippage_pct =
        get_num(s, "smart_close_slippage_pct", cfg.smart_close_slippage_pct);
    cfg.smart_close_adjust_tpsl =
        get_bool(s, "smart_close_adjust_tpsl", true);
    cfg.protect_sl_from_hold =
        get_bool(s, "protect_sl_from_hold", true);
    cfg.use_exit_spread_gate =
        get_bool(s, "use_exit_spread_gate", cfg.use_exit_spread_gate);
    cfg.tp_sl_anchor = get_str(s, "tp_sl_anchor", cfg.tp_sl_anchor);
    cfg.use_close_gap = get_bool(s, "use_close_gap", cfg.use_close_gap);
    cfg.close_gap_points =
        get_num(s, "close_gap_points", cfg.close_gap_points);
    cfg.close_gap_start_delay_ms =
        get_int(s, "close_gap_start_delay_ms",
                cfg.close_gap_start_delay_ms);
    // S8 broker-side protective bracket.
    cfg.broker_tp_sl_enabled =
        get_bool(s, "broker_tp_sl_enabled", false);
    cfg.broker_tp_pad_points =
        get_num(s, "broker_tp_pad_points", cfg.broker_tp_pad_points);
    cfg.broker_sl_pad_points =
        get_num(s, "broker_sl_pad_points", cfg.broker_sl_pad_points);
    cfg.breakeven_points =
        get_num(s, "breakeven_points", cfg.breakeven_points);
    cfg.trailing_points =
        get_num(s, "trailing_points", cfg.trailing_points);
    cfg.trailing_step_points =
        get_num(s, "trailing_step_points", cfg.trailing_step_points);
    cfg.protect_throttle_ms =
        get_int(s, "protect_throttle_ms", cfg.protect_throttle_ms);
    // S12 volume management (WP7 MinLot/LotStep aliases accepted).
    cfg.volume_risk_pct =
        get_num(s, "volume_risk_pct", get_num(s, "risk_percent", 0.0));
    cfg.volume_equity_divider =
        get_num(s, "volume_equity_divider",
                get_num(s, "equity_divider", 0.0));
    cfg.account_equity =
        get_num(s, "account_equity", get_num(s, "equity", 0.0));
    cfg.volume_min_lots =
        get_num(s, "volume_min_lots", get_num(s, "min_lot", 0.01));
    cfg.volume_max_lots =
        get_num(s, "volume_max_lots", get_num(s, "max_volume", 100.0));
    cfg.volume_step_lots =
        get_num(s, "volume_step_lots", get_num(s, "lot_step", 0.01));
    cfg.ntrades = get_int(s, "ntrades", 1);
    cfg.trace_enabled =
        get_bool(s, "trace_enabled", false);
    cfg.trace_quotes_csv =
        get_bool(s, "trace_quotes_csv", false);
    cfg.trace_dir = get_str(s, "trace_dir", cfg.trace_dir);
    cfg.trace_feed_window_ms =
        get_num(s, "trace_feed_window_ms", cfg.trace_feed_window_ms);
    cfg.use_microprice = get_int(s, "use_microprice",
                                 cfg.use_microprice ? 1 : 0) != 0;
    cfg.algo_execution = get_str(s, "algo_execution", cfg.algo_execution);
    cfg.algo_slices = get_int(s, "algo_slices", cfg.algo_slices);
    cfg.algo_interval_ms = get_int(s, "algo_interval_ms", cfg.algo_interval_ms);
    cfg.algo_min_qty_micro = get_int(s, "algo_min_qty_micro",
                                     cfg.algo_min_qty_micro);
    cfg.strategy           = get_str(s, "strategy", cfg.strategy);
    cfg.symbols            = get_str(s, "symbols", cfg.symbols);
    cfg.persist_encrypt = get_int(s, "persist_encrypt",
                                  cfg.persist_encrypt ? 1 : 0) != 0;
    cfg.ticks_key_path  = get_str(s, "ticks_key_path", cfg.ticks_key_path);
    cfg.journal_orders_path = get_str(s, "journal_orders_path",
                                     cfg.journal_orders_path);
    cfg.heartbeat_path  = get_str(s, "heartbeat_path", cfg.heartbeat_path);
    cfg.metrics_port       = static_cast<std::uint16_t>(get_int(
        s, "metrics_port", static_cast<int>(cfg.metrics_port)));
    cfg.persist_ticks      = get_bool(s, "persist_ticks", false);
    cfg.ticks_dir          = get_str(s, "ticks_dir", cfg.ticks_dir);
    cfg.order_venue        = get_str(s, "order_venue", cfg.order_venue);
    cfg.orderfix_host      = get_str(s, "orderfix_host", cfg.orderfix_host);
    cfg.orderfix_port      = get_u16(s, "orderfix_port", cfg.orderfix_port);
    cfg.orderfix_sender_comp_id =
        get_str(s, "orderfix_sender_comp_id", cfg.orderfix_sender_comp_id);
    cfg.orderfix_username  = get_str(s, "orderfix_username", cfg.orderfix_username);
    cfg.symbol            = get_str(s, "symbol", cfg.symbol);
    cfg.point             = get_num(s, "point", cfg.point);
    cfg.min_gap_points    = get_num(s, "min_gap_points", cfg.min_gap_points);
    cfg.lot               = get_num(s, "lot", cfg.lot);
    cfg.tp_points         = get_num(s, "tp_points", cfg.tp_points);
    cfg.sl_points         = get_num(s, "sl_points", cfg.sl_points);
    cfg.max_runtime_sec   = get_int(s, "max_runtime_sec", cfg.max_runtime_sec);
    cfg.close_after_sec   = get_int(s, "close_after_sec", cfg.close_after_sec);
    cfg.startup_cooldown_sec = get_int(s, "startup_cooldown_sec",
                                       cfg.startup_cooldown_sec);
    cfg.cfix_discover = get_bool(s, "cfix_discover", false);
    cfg.cfix_security_list = get_bool(s, "cfix_security_list", false);
    cfg.cfix_chunk    = get_int(s, "cfix_chunk", 100);
    cfg.stale_limit_sec   = get_num(s, "stale_limit_sec", cfg.stale_limit_sec);
    return cfg;
}

RiskLimits load_risk_limits(const std::string& path, bool* loaded) {
    return load_risk_limits(path, {}, loaded);
}

RiskLimits load_risk_limits(const std::string& path,
                            const std::vector<std::string>& symbols,
                            bool* loaded) {
    RiskLimits lim; // defaults
    if (loaded != nullptr) *loaded = false;
    const std::string s = slurp(path);
    if (s.empty()) {
        std::printf("config: %s missing or empty — using defaults\n", path.c_str());
        return lim;
    }
    if (loaded != nullptr) *loaded = true;

    lim.max_daily_loss      = get_num(s, "max_daily_loss", lim.max_daily_loss);
    lim.max_position_micro  = static_cast<Lots>(std::llround(
        get_num(s, "max_position_per_symbol", 0.1) * LOT_SCALE));
    lim.max_orders_per_hour = get_int(s, "max_orders_per_hour", lim.max_orders_per_hour);
    lim.max_open_positions  = get_int(s, "max_open_positions", lim.max_open_positions);
    lim.min_order_spacing_sec = get_int(s, "min_order_spacing_sec",
        get_int(s, "min_order_time_sec", lim.min_order_spacing_sec));
    lim.max_spread_points   = get_num(s, "max_spread_slow_points", lim.max_spread_points);
    lim.max_notional        = get_num(s, "max_notional", lim.max_notional);

    for (const auto& symbol : symbols) {
        if (symbol.empty()) continue;
        SymbolRiskLimit over;
        const std::string prefix = symbol + ".";
        if (key_pos(s, prefix + "max_position_per_symbol") != std::string::npos) {
            over.max_position_micro = static_cast<Lots>(std::llround(
                get_num(s, prefix + "max_position_per_symbol",
                        static_cast<double>(lim.max_position_micro) / LOT_SCALE) *
                LOT_SCALE));
        }
        if (key_pos(s, prefix + "max_notional") != std::string::npos) {
            over.max_notional =
                get_num(s, prefix + "max_notional", lim.max_notional);
        }
        if (over.max_position_micro.has_value() ||
            over.max_notional.has_value())
            lim.per_symbol.emplace(symbol, over);
    }
    return lim;
}

std::vector<std::string> lint_unknown_config_keys(
    const std::string& raw, const std::vector<std::string>& symbols) {
    std::vector<std::string> unknown;
    // Extract every `"name":` key in the flat JSON. Nested risk_limits are not
    // passed here (engine configs are flat); `provider.<id>.<field>` style keys
    // are single flat keys and are covered by the structured-prefix rule.
    std::size_t i = 0;
    const std::size_t n = raw.size();
    while (i < n) {
        if (raw[i] != '"') { ++i; continue; }
        // find the closing quote of a potential key
        std::size_t j = i + 1;
        std::string key;
        bool escaped = false;
        while (j < n) {
            const char c = raw[j];
            if (escaped) { key.push_back(c); escaped = false; ++j; continue; }
            if (c == '\\') { escaped = true; ++j; continue; }
            if (c == '"') break;
            key.push_back(c);
            ++j;
        }
        if (j >= n) break;
        // Is this a key? It must be followed by optional ws then ':'
        std::size_t k = j + 1;
        while (k < n && (raw[k] == ' ' || raw[k] == '\t' || raw[k] == '\r' ||
                         raw[k] == '\n'))
            ++k;
        const bool is_key = (k < n && raw[k] == ':');
        i = j + 1;
        if (!is_key || key.empty()) continue;
        if (hft::classify_cfg_key(key, symbols) == hft::CfgKeyKind::Unknown)
            unknown.push_back(std::move(key));
    }
    return unknown;
}

bool apply_risk_guard_file(const std::string& path,
                           const std::vector<std::string>& symbols,
                           RiskLimits& limits, std::size_t* applied,
                           std::string* error) {
    if (applied != nullptr) *applied = 0;
    std::ifstream in(path);
    if (!in) {
        if (error != nullptr) *error = "cannot open " + path;
        return false;
    }
    const auto trim = [](std::string s) {
        const std::size_t b = s.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) return std::string{};
        const std::size_t e = s.find_last_not_of(" \t\r\n");
        return s.substr(b, e - b + 1);
    };
    const auto parse_number = [](const std::string& s, double& out) {
        if (s.empty()) return false;
        char* end = nullptr;
        errno = 0;
        const double v = std::strtod(s.c_str(), &end);
        if (end == nullptr || *end != '\0' || errno == ERANGE ||
            !std::isfinite(v))
            return false;
        out = v;
        return true;
    };
    const auto known_symbol = [&](const std::string& symbol) {
        return std::find(symbols.begin(), symbols.end(), symbol) !=
               symbols.end();
    };
    const auto parse_micro = [](double lots) {
        return static_cast<Lots>(std::llround(lots * LOT_SCALE));
    };

    std::string line;
    std::size_t line_no = 0;
    std::size_t count = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (line_no == 1 && line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF)
            line.erase(0, 3);
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": expected key=value";
            return false;
        }
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));
        double number = 0.0;
        if (!parse_number(value, number)) {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": not a finite number: " + value;
            return false;
        }

        const std::size_t dot = key.rfind('.');
        if (dot != std::string::npos) {
            const std::string symbol = key.substr(0, dot);
            const std::string field = key.substr(dot + 1);
            if (!known_symbol(symbol)) {
                if (error != nullptr)
                    *error = "line " + std::to_string(line_no) +
                             ": symbol not in config: " + symbol;
                return false;
            }
            SymbolRiskLimit& over = limits.per_symbol[symbol];
            if (field == "max_position_per_symbol") {
                over.max_position_micro = parse_micro(number);
            } else if (field == "max_notional") {
                over.max_notional = number;
            } else {
                if (error != nullptr)
                    *error = "line " + std::to_string(line_no) +
                             ": unsupported risk guard key: " + key;
                return false;
            }
        } else if (key == "max_daily_loss") {
            limits.max_daily_loss = number;
        } else if (key == "max_position_per_symbol") {
            limits.max_position_micro = parse_micro(number);
        } else if (key == "max_orders_per_hour") {
            limits.max_orders_per_hour = static_cast<int>(std::llround(number));
        } else if (key == "min_order_spacing_sec") {
            limits.min_order_spacing_sec = static_cast<int>(std::llround(number));
        } else if (key == "max_open_positions") {
            limits.max_open_positions = static_cast<int>(std::llround(number));
        } else if (key == "max_spread_slow_points") {
            limits.max_spread_points = number;
        } else if (key == "max_notional") {
            limits.max_notional = number;
        } else {
            if (error != nullptr)
                *error = "line " + std::to_string(line_no) +
                         ": unsupported risk guard key: " + key;
            return false;
        }
        ++count;
    }
    std::string valid_error;
    if (!limits.valid(&valid_error)) {
        if (error != nullptr) *error = valid_error;
        return false;
    }
    if (applied != nullptr) *applied = count;
    return true;
}

} // namespace hft
