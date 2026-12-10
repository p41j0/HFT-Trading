#include "connections_ui.hpp"

#include "ui_common.hpp"

#include "hft/config.hpp"
#include "hft/config_schema.hpp"
#include "hft/config_export.hpp"
#include "hft/cfix_symbols.hpp"
#include "hft/fix_username.hpp"
#include "hft/fix_session.hpp"
#include "hft/tls_socket.hpp"
#include "hft/strategy_override_schema.hpp"
#include "hft/connection_catalogue.hpp"
#include "hft/connection_profiles.hpp"
#include "hft/connections.hpp"
#include "hft/connector_catalogue.hpp"
#include "hft/types.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>
#include <windows.h>
#include <iphlpapi.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cmath>
#include <atomic>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hft::ui {
namespace {

// Shared neon-cyberpunk tokens + section_label (Fase 0.5): no local copies.
using namespace hft::ui::theme;

struct Mt5Editor {
    Mt5Profile  p{};
    std::string original;
    bool        is_new = true;
    bool        active = false;
};

struct CTradeEditor {
    CTradeProfile p{};
    std::string   original;
    bool          is_new = true;
    bool          active = false;
};

struct Mt4Editor {
    Mt4Profile  p{};
    std::string original;
    bool        is_new = true;
    bool        active = false;
};

struct EngineChild {
    HANDLE        process = nullptr;
    DWORD         pid = 0;
    bool          running = false;
    DWORD         exit_code = 0;
    Nanos         started_ns = 0;
    std::string   log_path;
    std::string   command;
    std::string   status;
    std::string   fatal;  // last FATAL line from the child log, if it exited
};

ProfileStore                g_store;
std::vector<Mt5Profile>     g_mt5;
std::vector<Mt4Profile>     g_mt4;
std::vector<CTradeProfile>  g_ctrade;
Mt5Editor                   g_mt5_edit;
Mt4Editor                   g_mt4_edit;
CTradeEditor                g_ctrade_edit;
EngineChild                 g_child;
bool                        g_ready = false;
std::string                 g_notice;
Nanos                       g_notice_ns = 0;
bool                        g_engine_active = false;
bool                        g_restart_required = false;
Nanos                       g_stop_requested_ns = 0;
int                         g_mt5_probe_state = 0; // 1 ok, 2 partial, 3 fail
std::string                 g_mt5_probe_text;
int                         g_mt4_probe_state = 0;
std::string                 g_mt4_probe_text;
int                         g_ct_probe_state = 0;
std::string                 g_ct_probe_text;
std::string                 g_ct_probe_detail;  // full logon probe output

// cFIX symbols editor (runtime override -> state/cfix_symbols.ini -> engine
// --cfix-symbols). Loaded from the selected strategy config on demand; never
// edits the repo config.
struct CfixSymRow {
    std::string name;
    std::string security_id;
    std::string point;
    std::string contract_size;
    std::string max_spread_points;
};
std::vector<CfixSymRow> g_cfix_sym_rows;
std::string             g_cfix_sym_src;      // config the rows came from
std::string             g_cfix_sym_status;
bool                    g_cfix_sym_override = false; // pass at START

// S1 connections catalogue. Routing metadata only: no login, password or
// secret ever enters these fields or the catalogue file on disk.
std::vector<DiscoveredServer> g_catalogue;
std::string                 g_catalogue_path;
bool                        g_catalogue_loaded = false;
char                        g_scan_path[512] = {};
std::string                 g_scan_status;
std::string                 g_cat_filter;
bool                        g_cat_mt5 = true;
bool                        g_cat_ctrade = true;
bool                        g_cat_fix44 = true;
bool                        g_cat_mt4 = true;
bool                        g_cat_ctrader = true;
bool                        g_cat_feed = true;
bool                        g_cat_trade_only = false;
bool                        g_cat_reachable_only = false;
int                         g_cat_sort = 0;
// "Find endpoints" panel state (Batch A2): one source selector + its inputs.
int                         g_find_kind = 0;      // 0 MT5,1 MT4,2 cTrader,3 FIX44,4 Feed
int                         g_find_feed_method = 0; // 0 UDP,1 DPDK,2 Replay
std::string                 g_find_status;
std::string                 g_find_ct_status;    // cTrader registry status
std::string                 g_find_fix_status;   // FIX 4.4 registry status
std::string                 g_find_replay_path;
std::string                 g_cat_selected_key;
std::string                 g_cat_probe;
char                        g_cat_server[128] = {};
char                        g_cat_host[256] = {};
int                         g_cat_port = 0;
int                         g_cat_kind = 0;
bool                        g_cat_trade = false;
char                        g_cat_note[192] = {};
std::string                 g_saved_filter;
int                         g_open_tab = 0;
bool                        g_cat_delete_requested = false;

// S25 Connector SDK: offline descriptor browser and template workspace. No
// credential value is held here and no socket is opened by this tab.
std::string                 g_conn_filter;
bool                        g_conn_fix = true;
bool                        g_conn_ct = true;
bool                        g_conn_api = true;
bool                        g_conn_itch = true;
bool                        g_conn_ea = true;
bool                        g_conn_server = true;
bool                        g_conn_feed = true;
bool                        g_conn_replay = true;
bool                        g_conn_remote = true;
bool                        g_conn_universal = true;
bool                        g_conn_native = true;
bool                        g_conn_template = true;
bool                        g_conn_catalogued = true;
bool                        g_conn_deferred = false;
int                         g_conn_sort = 0;
std::string                 g_conn_selected_id;
ConnectorRoute              g_conn_route;
std::string                 g_conn_status;
std::string                 g_conn_template_text;

std::string trim_copy(const std::string& s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e &&
           (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' ||
                     s[e - 1] == '\r' || s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

std::string exe_dir() {
    char path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return ".";
    const std::string p(path, n);
    const std::size_t slash = p.find_last_of("/\\");
    return slash == std::string::npos ? "." : p.substr(0, slash);
}

std::string state_dir() {
    char base[32768] = {};
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", base,
                                       static_cast<DWORD>(sizeof(base)));
    if (n == 0 || n >= sizeof(base)) {
        n = GetEnvironmentVariableA("APPDATA", base,
                                    static_cast<DWORD>(sizeof(base)));
    }
    std::string dir = (n > 0 && n < sizeof(base)) ? std::string(base, n) : ".";
    dir += "\\hft-platform";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::string resolve_config(const std::string& raw) {
    const std::string text = trim_copy(raw);
    if (text.empty()) return {};
    std::error_code ec;
    const std::filesystem::path p(text);
    if (p.is_absolute()) {
        if (!std::filesystem::is_regular_file(p, ec)) return {};
        const auto a = std::filesystem::weakly_canonical(p, ec);
        return ec ? p.string() : a.string();
    }
    const std::filesystem::path bases[] = {
        std::filesystem::current_path(ec), std::filesystem::path(exe_dir())};
    for (std::filesystem::path base : bases) {
        for (int up = 0; up < 7 && !base.empty(); ++up) {
            const std::filesystem::path candidate = base / p;
            if (std::filesystem::is_regular_file(candidate, ec)) {
                const auto a = std::filesystem::weakly_canonical(candidate, ec);
                return ec ? candidate.string() : a.string();
            }
            const std::filesystem::path parent = base.parent_path();
            if (parent == base) break;
            base = parent;
        }
    }
    return {};
}

std::string format_number(double value) {
    std::ostringstream out;
    out << std::setprecision(12) << std::defaultfloat << value;
    return out.str();
}

// M6: validate a per-symbol value set against the shared override schema so the
// UI accepts exactly what the engine accepts. `current_value` returns the UI
// value for a schema field name (nullptr for fields the struct does not carry).
bool symbol_baseline_ok(const SymbolBaseline& s, std::string* error) {
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) *error = message;
        return false;
    };
    const auto num = [&](const char* name) -> const double* {
        const std::string n(name);
        if (n == "min_gap_points") return &s.min_gap_points;
        if (n == "max_spread_points") return &s.max_spread_points;
        if (n == "lot") return &s.lot;
        if (n == "combined_target_points") return &s.combined_target_points;
        if (n == "leg_tp_points") return &s.leg_tp_points;
        if (n == "leg_sl_points") return &s.leg_sl_points;
        if (n == "tp_points") return &s.tp_points;
        if (n == "sl_points") return &s.sl_points;
        if (n == "pair_confirm_ms") return &s.pair_confirm_ms;
        if (n == "pair_tp_money") return &s.pair_tp_money;
        if (n == "pair_sl_money") return &s.pair_sl_money;
        if (n == "min_hold_sec") return &s.min_hold_sec;
        if (n == "random_close_from_sec") return &s.random_close_from_sec;
        if (n == "random_close_to_sec") return &s.random_close_to_sec;
        if (n == "commission_points") return &s.commission_points;
        if (n == "slippage_buffer_points") return &s.slippage_buffer_points;
        if (n == "lead_decay_points") return &s.lead_decay_points;
        if (n == "exit_dev_points") return &s.exit_dev_points;
        if (n == "entry_limit_offset_points")
            return &s.entry_limit_offset_points;
        if (n == "close_gap_points") return &s.close_gap_points;
        if (n == "close_gap_start_delay_ms")
            return &s.close_gap_start_delay_ms;
        if (n == "exit_gap_widen_points") return &s.exit_gap_widen_points;
        if (n == "momentum_entry_points") return &s.momentum_entry_points;
        if (n == "momentum_exit_points") return &s.momentum_exit_points;
        if (n == "gap_max_fast_spread_ratio") return &s.max_fast_spread_ratio;
        if (n == "gap_max_slow_spread_ratio") return &s.max_slow_spread_ratio;
        if (n == "gap_exit_max_fast_spread_ratio")
            return &s.exit_max_fast_spread_ratio;
        if (n == "gap_exit_max_slow_spread_ratio")
            return &s.exit_max_slow_spread_ratio;
        if (n == "gap_min_gap_fast_points") return &s.min_gap_fast_points;
        if (n == "gap_min_fast_coef") return &s.min_fast_coef;
        if (n == "broker_tp_pad_points") return &s.broker_tp_pad_points;
        if (n == "broker_sl_pad_points") return &s.broker_sl_pad_points;
        if (n == "breakeven_points") return &s.breakeven_points;
        if (n == "trailing_points") return &s.trailing_points;
        if (n == "trailing_step_points") return &s.trailing_step_points;
        if (n == "smart_close_slippage_pct")
            return &s.smart_close_slippage_pct;
        return nullptr;
    };
    const auto integer = [&](const char* name) -> const int* {
        const std::string n(name);
        if (n == "signal_mode") return &s.signal_mode;
        if (n == "momentum_window_ms") return &s.momentum_window_ms;
        if (n == "gap_fast_ticks") return &s.gap_fast_ticks;
        if (n == "persist_prints") return &s.persist_prints;
        if (n == "persist_window_ms") return &s.persist_window_ms;
        if (n == "quote_max_age_ms") return &s.quote_max_age_ms;
        if (n == "window") return &s.window;
        if (n == "pair_slots") return &s.pair_slots;
        if (n == "protect_throttle_ms") return &s.protect_throttle_ms;
        if (n == "close_after_sec") return &s.close_after_sec;
        return nullptr;
    };
    const auto text = [&](const char* name) -> const std::string* {
        const std::string n(name);
        if (n == "exit_mode") return &s.exit_mode;
        if (n == "entry_order_type") return &s.entry_order_type;
        if (n == "tp_sl_anchor") return &s.tp_sl_anchor;
        return nullptr;
    };

    for (std::size_t i = 0; i < hft::kOverrideFieldCount; ++i) {
        const hft::OverrideField& f = hft::kOverrideFields[i];
        const std::string fname(f.name);
        if (f.kind == hft::OverrideKind::Enum) {
            const std::string* v = text(f.name);
            if (v != nullptr && !hft::override_enum_allowed(f, *v))
                return fail(fname + " is not an allowed value");
            continue;
        }
        double value = 0.0;
        if (fname == "use_close_gap") {
            value = s.use_close_gap ? 1.0 : 0.0;
        } else if (fname == "broker_tp_sl_enabled") {
            value = s.broker_tp_sl_enabled ? 1.0 : 0.0;
        } else if (fname == "smart_close_enabled") {
            value = s.smart_close_enabled ? 1.0 : 0.0;
        } else if (fname == "smart_close_adjust_tpsl") {
            value = s.smart_close_adjust_tpsl ? 1.0 : 0.0;
        } else if (fname == "use_exit_spread_gate") {
            value = s.use_exit_spread_gate ? 1.0 : 0.0;
        } else if (fname == "protect_sl_from_hold") {
            value = s.protect_sl_from_hold ? 1.0 : 0.0;
        } else if (const double* d = num(f.name)) {
            if (!std::isfinite(*d))
                return fail(fname + " must be finite");
            value = *d;
        } else if (const int* iv = integer(f.name)) {
            value = static_cast<double>(*iv);
        } else {
            continue;
        }
        if (!hft::override_number_allowed(f, value))
            return fail(fname + " is out of range");
    }
    // Constraints the flat schema cannot express.
    if (s.lot <= 0.0) return fail("lot must be above 0");
    const long long micro = std::llround(s.lot * LOT_SCALE);
    if (micro <= 0 ||
        std::fabs(s.lot * LOT_SCALE - static_cast<double>(micro)) > 1e-6)
        return fail("lot must step by 0.01");
    if (s.random_close_from_sec > s.random_close_to_sec)
        return fail("random_close_from_sec must not exceed random_close_to_sec");
    return true;
}

bool baseline_values_ok(const StrategyBaseline& b, std::string* error) {
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) *error = message;
        return false;
    };
    if (!b.loaded)
        return fail("baseline is not loaded from the selected config");
    if (b.symbol.empty())
        return fail("config has no symbol");
    for (const char c : b.symbol)
        if (c == '"' || c == '\\' ||
            static_cast<unsigned char>(c) < 0x20)
            return fail("symbol has unsupported characters");
    for (const auto& [symbol, values] : b.symbols) {
        std::string message;
        if (!symbol_baseline_ok(values, &message))
            return fail(symbol + ": " + message);
    }
    return true;
}

// Read-only view of the selected symbol's values for display. A missing entry
// (e.g. before the first load) yields built-in defaults so the panel can still
// render without mutating the map from a const path.
const SymbolBaseline& selected_baseline(const StrategyBaseline& b) {
    static const SymbolBaseline kDefault{};
    const auto it = b.symbols.find(b.symbol);
    return it == b.symbols.end() ? kDefault : it->second;
}

// P4: classify where the currently shown value came from.
//   cfg      = inherits the value loaded from config
//   risk     = max_spread_points defaulted from risk_limits.json
//   override = operator changed it in the UI (pending START)
const char* field_source(const char* field, double current, double loaded,
                         bool risk_backed) {
    if (current != loaded) return "override";
    if (risk_backed && std::string(field) == "max_spread_points") return "risk";
    return "cfg";
}

// P4: stable fingerprint of all per-symbol values, used to decide whether the
// engine is running settings that differ from what the panel now shows.
std::string baseline_fingerprint(const StrategyBaseline& b) {
    std::string out;
    for (const auto& [sym, s] : b.symbols) {
        char buf[512];
        std::snprintf(
            buf, sizeof(buf),
            "%s|%.6f,%.6f,%.6f,%s,%.6f,%.6f,%.6f,%.6f,%.6f,%d,%.6f,%.6f,"
            "%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%d,%d,%s,%.6f,%d,%.6f,%.6f,%s;",
            sym.c_str(), s.min_gap_points, s.max_spread_points, s.lot,
            s.exit_mode.c_str(), s.combined_target_points, s.leg_tp_points,
            s.leg_sl_points, s.tp_points, s.sl_points, s.signal_mode,
            s.commission_points, s.min_hold_sec, s.random_close_from_sec,
            s.random_close_to_sec, s.pair_confirm_ms, s.pair_tp_money,
            s.pair_sl_money, s.exit_dev_points, s.window, s.pair_slots,
            s.entry_order_type.c_str(), s.entry_limit_offset_points,
            s.use_close_gap ? 1 : 0, s.close_gap_points,
            s.close_gap_start_delay_ms, s.tp_sl_anchor.c_str());
        out += buf;
        char extra[320];
        std::snprintf(
            extra, sizeof(extra),
            "%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%d,%d,%d,%d,%d,%d,%d;",
            s.broker_tp_pad_points, s.broker_sl_pad_points,
            s.breakeven_points, s.trailing_points, s.trailing_step_points,
            s.smart_close_slippage_pct, s.protect_throttle_ms,
            s.close_after_sec, s.smart_close_adjust_tpsl ? 1 : 0,
            s.use_exit_spread_gate ? 1 : 0, s.protect_sl_from_hold ? 1 : 0,
            s.broker_tp_sl_enabled ? 1 : 0, s.smart_close_enabled ? 1 : 0);
        out += extra;
        char llp[160];
        std::snprintf(llp, sizeof(llp), "%d,%d,%d,%.6f,%.6f;",
                      s.persist_prints, s.persist_window_ms,
                      s.quote_max_age_ms, s.slippage_buffer_points,
                      s.lead_decay_points);
        out += llp;
        char risk[96];
        std::snprintf(risk, sizeof(risk), "%.6f,%.6f;",
                      s.risk_max_position, s.risk_max_notional);
        out += risk;
    }
    char rglobal[192];
    std::snprintf(rglobal, sizeof(rglobal), "|%.6f,%.6f,%d,%d,%d,%.6f,%.6f;",
                  b.risk_max_daily_loss, b.risk_max_position,
                  b.risk_max_orders_per_hour, b.risk_min_order_spacing_sec,
                  b.risk_max_open_positions, b.risk_max_spread_slow_points,
                  b.risk_max_notional);
    out += rglobal;
    return out;
}

bool load_strategy_baseline(const std::string& cfg_path, StrategyBaseline& b,
                            const std::string& want_symbol,
                            std::string* error) {
    const bool enabled = b.enabled;
    b.loaded = false;
    b.source_config = cfg_path;
    b.error.clear();
    b.symbols.clear();
    b.loaded_values.clear();
    b.max_spread_from_risk.clear();

    bool loaded = false;
    const AppConfig cfg = load_app_config(cfg_path, &loaded);
    if (!loaded) {
        b.error = "config not loaded: " + cfg_path;
        if (error != nullptr) *error = b.error;
        return false;
    }
    const std::vector<std::string> symbols = split_list(cfg.symbols);
    if (symbols.empty()) {
        b.error = "config has no symbols";
        if (error != nullptr) *error = b.error;
        return false;
    }
    std::size_t symbol_index = 0;
    std::string symbol_error;
    if (!select_config_symbol(symbols, want_symbol, &symbol_index,
                              &symbol_error)) {
        b.error = symbol_error;
        if (error != nullptr) *error = b.error;
        return false;
    }
    const std::string symbol = symbols[symbol_index];

    RiskLimits limits{};
    const auto apply_guard = [&](const std::filesystem::path& path) {
        std::size_t applied = 0;
        std::string guard_error;
        if (!apply_risk_guard_file(path.string(), symbols, limits, &applied,
                                   &guard_error)) {
            b.error = path.filename().string() + ": " + guard_error;
            if (error != nullptr) *error = b.error;
            return false;
        }
        return true;
    };
    bool guard_loaded = false;
    const std::filesystem::path state_guard =
        std::filesystem::path(state_dir()) / "risk_guard.ini";
    if (std::filesystem::exists(state_guard)) {
        std::ifstream sf(state_guard);
        std::string text((std::istreambuf_iterator<char>(sf)),
                         std::istreambuf_iterator<char>());
        if (text.find("# Source config: " + cfg_path) != std::string::npos) {
            if (!apply_guard(state_guard)) return false;
            guard_loaded = true;
        }
    }
    if (!guard_loaded) {
        const std::filesystem::path sibling =
            std::filesystem::path(cfg_path).parent_path() / "risk_guard.ini";
        if (std::filesystem::exists(sibling) && !apply_guard(sibling))
            return false;
    }
    b.risk_max_daily_loss = limits.max_daily_loss;
    b.risk_max_position =
        static_cast<double>(limits.max_position_micro) / LOT_SCALE;
    b.risk_max_orders_per_hour = limits.max_orders_per_hour;
    b.risk_min_order_spacing_sec = limits.min_order_spacing_sec;
    b.risk_max_open_positions = limits.max_open_positions;
    b.risk_max_spread_slow_points = limits.max_spread_points;
    b.risk_max_notional = limits.max_notional;

    // P1: resolve every configured symbol so each gets its own tp/sl (and the
    // rest of the baseline) instead of a single edited symbol.
    b.symbol = symbol;
    b.symbols.clear();
    for (const auto& sym : symbols) {
        const std::string prefix = sym + ".";
        SymbolBaseline& sb = b.symbols[sym];
        sb.min_gap_points    = lookup_num(cfg.raw, prefix + "min_gap_points",
                                          cfg.min_gap_points);
        sb.max_spread_points = lookup_num(cfg.raw, prefix + "max_spread_points",
                                          limits.max_spread_points);
        // P4 badge: the max-spread default came from the explicit risk guard
        // rather than the config when no "<SYM>.max_spread_points" key exists.
        b.max_spread_from_risk[sym] =
            lookup_str(cfg.raw, prefix + "max_spread_points", "").empty();
        sb.lot               = lookup_num(cfg.raw, prefix + "lot", cfg.lot);
        const RiskLimits effective = limits.for_symbol(sym);
        sb.risk_max_position =
            static_cast<double>(effective.max_position_micro) / LOT_SCALE;
        sb.risk_max_notional = limits.max_notional_for(sym);
        const std::string sym_engines =
            lookup_str(cfg.raw, prefix + "engines", cfg.strategy);
        const bool sym_twoleg = sym_engines.find("twoleg") != std::string::npos ||
                                sym_engines.find("multileg") != std::string::npos;
        const bool sym_llp =
            sym_engines.find("leadlag_persistence") != std::string::npos;
        const std::string default_exit_mode =
            sym_llp ? "tpsl" : (sym_twoleg ? "combined_gap" : "tpsl");
        std::string sym_exit_mode =
            lookup_str(cfg.raw, prefix + "exit_mode", default_exit_mode);
        if (sym_exit_mode.empty()) sym_exit_mode = default_exit_mode;
        if (sym_llp) sym_exit_mode = "tpsl";
        if (!sym_twoleg && sym_exit_mode == "combined_gap")
            sym_exit_mode = "tpsl";
        sb.engines = sym_engines;
        sb.exit_mode = sym_exit_mode;
        sb.combined_target_points =
            lookup_num(cfg.raw, prefix + "combined_target_points", 30.0);
        sb.leg_tp_points =
            lookup_num(cfg.raw, prefix + "leg_tp_points", 3000.0);
        sb.leg_sl_points =
            lookup_num(cfg.raw, prefix + "leg_sl_points", 3000.0);
        sb.tp_points = lookup_num(cfg.raw, prefix + "tp_points", cfg.tp_points);
        sb.sl_points = lookup_num(cfg.raw, prefix + "sl_points", cfg.sl_points);
        sb.commission_points = lookup_num(
            cfg.raw, prefix + "commission_points", cfg.commission_points);
        sb.signal_mode = static_cast<int>(std::llround(lookup_num(
            cfg.raw, prefix + "signal_mode",
            sym_llp ? 1.0 : static_cast<double>(cfg.signal_mode))));
        sb.min_hold_sec = lookup_num(cfg.raw, prefix + "min_hold_sec",
                                     cfg.min_hold_sec);
        sb.random_close_from_sec =
            lookup_num(cfg.raw, prefix + "random_close_from_sec",
                       cfg.random_close_from_sec);
        sb.random_close_to_sec =
            lookup_num(cfg.raw, prefix + "random_close_to_sec",
                       cfg.random_close_to_sec);
        sb.pair_confirm_ms =
            lookup_num(cfg.raw, prefix + "pair_confirm_ms", 0.0);
        sb.pair_tp_money = lookup_num(cfg.raw, prefix + "pair_tp_money", 0.0);
        sb.pair_sl_money = lookup_num(cfg.raw, prefix + "pair_sl_money", 0.0);
        sb.exit_dev_points = lookup_num(cfg.raw, prefix + "exit_dev_points",
                                        5.0);
        sb.window = static_cast<int>(
            std::llround(lookup_num(cfg.raw, prefix + "window", 32.0)));
        sb.pair_slots = static_cast<int>(
            std::llround(lookup_num(cfg.raw, prefix + "pair_slots", 1.0)));
        sb.entry_order_type = lookup_str(cfg.raw, prefix + "entry_order_type",
                                         cfg.entry_order_type);
        sb.entry_limit_offset_points =
            lookup_num(cfg.raw, prefix + "entry_limit_offset_points",
                       cfg.entry_limit_offset_points);
        sb.use_close_gap =
            lookup_num(cfg.raw, prefix + "use_close_gap",
                       cfg.use_close_gap ? 1.0 : 0.0) != 0.0;
        sb.close_gap_points = lookup_num(cfg.raw, prefix + "close_gap_points",
                                         cfg.close_gap_points);
        sb.close_gap_start_delay_ms =
            lookup_num(cfg.raw, prefix + "close_gap_start_delay_ms",
                       cfg.close_gap_start_delay_ms);
        sb.exit_gap_widen_points =
            lookup_num(cfg.raw, prefix + "exit_gap_widen_points", 0.0);
        sb.momentum_entry_points =
            lookup_num(cfg.raw, prefix + "momentum_entry_points", 0.0);
        sb.momentum_exit_points =
            lookup_num(cfg.raw, prefix + "momentum_exit_points", 0.0);
        sb.momentum_window_ms = static_cast<int>(std::llround(lookup_num(
            cfg.raw, prefix + "momentum_window_ms", 1000.0)));
        sb.tp_sl_anchor = lookup_str(cfg.raw, prefix + "tp_sl_anchor",
                                     cfg.tp_sl_anchor);
        sb.max_fast_spread_ratio = lookup_num(
            cfg.raw, prefix + "gap_max_fast_spread_ratio", 3.0);
        sb.max_slow_spread_ratio = lookup_num(
            cfg.raw, prefix + "gap_max_slow_spread_ratio", 3.0);
        sb.exit_max_fast_spread_ratio = lookup_num(
            cfg.raw, prefix + "gap_exit_max_fast_spread_ratio", 5.0);
        sb.exit_max_slow_spread_ratio = lookup_num(
            cfg.raw, prefix + "gap_exit_max_slow_spread_ratio", 5.0);
        sb.min_gap_fast_points =
            lookup_num(cfg.raw, prefix + "gap_min_gap_fast_points", 0.0);
        sb.gap_fast_ticks = static_cast<int>(std::llround(
            lookup_num(cfg.raw, prefix + "gap_fast_ticks", 3.0)));
        sb.min_fast_coef =
            lookup_num(cfg.raw, prefix + "gap_min_fast_coef", 0.0);
        // Per-symbol exit protection (global cfg fallback).
        sb.broker_tp_sl_enabled =
            lookup_num(cfg.raw, prefix + "broker_tp_sl_enabled",
                       cfg.broker_tp_sl_enabled ? 1.0 : 0.0) != 0.0;
        sb.broker_tp_pad_points =
            lookup_num(cfg.raw, prefix + "broker_tp_pad_points",
                       cfg.broker_tp_pad_points);
        sb.broker_sl_pad_points =
            lookup_num(cfg.raw, prefix + "broker_sl_pad_points",
                       cfg.broker_sl_pad_points);
        sb.breakeven_points = lookup_num(
            cfg.raw, prefix + "breakeven_points", cfg.breakeven_points);
        sb.trailing_points = lookup_num(
            cfg.raw, prefix + "trailing_points", cfg.trailing_points);
        sb.trailing_step_points = lookup_num(
            cfg.raw, prefix + "trailing_step_points",
            cfg.trailing_step_points);
        sb.protect_throttle_ms = static_cast<int>(std::llround(
            lookup_num(cfg.raw, prefix + "protect_throttle_ms",
                       cfg.protect_throttle_ms)));
        sb.smart_close_enabled =
            lookup_num(cfg.raw, prefix + "smart_close_enabled",
                       cfg.smart_close_enabled ? 1.0 : 0.0) != 0.0;
        sb.smart_close_slippage_pct =
            lookup_num(cfg.raw, prefix + "smart_close_slippage_pct",
                       cfg.smart_close_slippage_pct);
        sb.smart_close_adjust_tpsl =
            lookup_num(cfg.raw, prefix + "smart_close_adjust_tpsl",
                       cfg.smart_close_adjust_tpsl ? 1.0 : 0.0) != 0.0;
        sb.close_after_sec = static_cast<int>(std::llround(lookup_num(
            cfg.raw, prefix + "close_after_sec",
            sym_llp ? 60.0 : static_cast<double>(cfg.close_after_sec))));
        sb.use_exit_spread_gate =
            lookup_num(cfg.raw, prefix + "use_exit_spread_gate",
                       cfg.use_exit_spread_gate ? 1.0 : 0.0) != 0.0;
        sb.protect_sl_from_hold =
            lookup_num(cfg.raw, prefix + "protect_sl_from_hold",
                       cfg.protect_sl_from_hold ? 1.0 : 0.0) != 0.0;
        sb.persist_prints = static_cast<int>(std::llround(
            lookup_num(cfg.raw, prefix + "persist_prints", 3.0)));
        sb.persist_window_ms = static_cast<int>(std::llround(
            lookup_num(cfg.raw, prefix + "persist_window_ms", 250.0)));
        sb.quote_max_age_ms = static_cast<int>(std::llround(
            lookup_num(cfg.raw, prefix + "quote_max_age_ms", 250.0)));
        sb.slippage_buffer_points = lookup_num(
            cfg.raw, prefix + "slippage_buffer_points", 5.0);
        sb.lead_decay_points =
            lookup_num(cfg.raw, prefix + "lead_decay_points", 10.0);
    }
    b.loaded_values = b.symbols;
    b.leadlag_persistence_enabled = cfg.leadlag_persistence_enabled;
    b.loaded = true;
    b.enabled = enabled;

    std::string message;
    if (!baseline_values_ok(b, &message)) {
        b.loaded = false;
        b.error = message;
        if (error != nullptr) *error = message;
        return false;
    }
    return true;
}

bool write_risk_guard(const StrategyBaseline& b, std::string* out_path,
                      std::string* error) {
    if (out_path != nullptr) out_path->clear();
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) *error = message;
        return false;
    };
    RiskLimits guard;
    guard.max_daily_loss = b.risk_max_daily_loss;
    guard.max_position_micro = static_cast<Lots>(
        std::llround(b.risk_max_position * LOT_SCALE));
    guard.max_orders_per_hour = b.risk_max_orders_per_hour;
    guard.min_order_spacing_sec = b.risk_min_order_spacing_sec;
    guard.max_open_positions = b.risk_max_open_positions;
    guard.max_spread_points = b.risk_max_spread_slow_points;
    guard.max_notional = b.risk_max_notional;
    for (const auto& [symbol, sb] : b.symbols) {
        SymbolRiskLimit over;
        over.max_position_micro = static_cast<Lots>(
            std::llround(sb.risk_max_position * LOT_SCALE));
        over.max_notional = sb.risk_max_notional;
        guard.per_symbol[symbol] = over;
    }
    std::string valid_error;
    if (!guard.valid(&valid_error))
        return fail("risk guard: " + valid_error);

    const std::filesystem::path out =
        std::filesystem::path(state_dir()) / "risk_guard.ini";
    std::ofstream file(out, std::ios::trunc);
    if (!file) return fail("cannot write " + out.string());
    file << "# Generated by hft_ui Strategy Trading at START.\n"
         << "# Source config: " << b.source_config << "\n"
         << "# RISK GUARD: explicit hard caps; not strategy alpha.\n"
         << "max_daily_loss=" << format_number(b.risk_max_daily_loss) << "\n"
         << "max_position_per_symbol=" << format_number(b.risk_max_position)
         << "\n"
         << "max_orders_per_hour=" << b.risk_max_orders_per_hour << "\n"
         << "min_order_spacing_sec=" << b.risk_min_order_spacing_sec << "\n"
         << "max_open_positions=" << b.risk_max_open_positions << "\n"
         << "max_spread_slow_points="
         << format_number(b.risk_max_spread_slow_points) << "\n"
         << "max_notional=" << format_number(b.risk_max_notional) << "\n";
    for (const auto& [symbol, sb] : b.symbols) {
        file << symbol << ".max_position_per_symbol="
             << format_number(sb.risk_max_position) << "\n";
        file << symbol << ".max_notional="
             << format_number(sb.risk_max_notional) << "\n";
    }
    if (out_path != nullptr) *out_path = out.string();
    return true;
}

bool write_strategy_override(const std::string& cfg_path,
                             const StrategyBaseline& b,
                             std::string* out_path, std::string* error) {
    if (out_path != nullptr) out_path->clear();
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) *error = message;
        return false;
    };
    std::string values_error;
    if (!baseline_values_ok(b, &values_error)) return fail(values_error);
    if (b.source_config != cfg_path)
        return fail("baseline was loaded from another config; reload it first");

    bool cfg_loaded = false;
    const AppConfig cfg = load_app_config(cfg_path, &cfg_loaded);
    if (!cfg_loaded) return fail("config not loaded: " + cfg_path);

    // P1: write a per-symbol block for every configured symbol that the
    // baseline knows about, so each symbol keeps its own tp/sl (and the rest
    // of the thresholds). Missing symbols fall back to the config value.
    const std::vector<std::string> configured = split_list(cfg.symbols);
    if (configured.empty()) return fail("config has no symbols");

    const std::filesystem::path out =
        std::filesystem::path(state_dir()) / "strategy_override.ini";
    std::ofstream file(out, std::ios::trunc);
    if (!file) return fail("cannot write " + out.string());
    file << "# Generated by hft_ui Strategy Trading at START.\n"
         << "# Source config: " << cfg_path << "\n"
         << "# Only strategy/risk thresholds; no ports or passwords.\n";

    std::size_t written = 0;
    for (const auto& sym : configured) {
        const auto it = b.symbols.find(sym);
        if (it == b.symbols.end()) continue;
        const SymbolBaseline& sb = it->second;
        const long long micro = std::llround(sb.lot * LOT_SCALE);
        const long long cap =
            std::llround(sb.risk_max_position * LOT_SCALE);
        if (cap > 0 && micro > cap)
            return fail(sym + ": lot exceeds risk max_position_per_symbol");
        file << sym << ".min_gap_points="
             << format_number(sb.min_gap_points) << "\n"
             << sym << ".max_spread_points="
             << format_number(sb.max_spread_points) << "\n"
             << sym << ".lot=" << format_number(sb.lot) << "\n"
             << sym << ".exit_mode=" << sb.exit_mode << "\n"
             << sym << ".combined_target_points="
             << format_number(sb.combined_target_points) << "\n"
             << sym << ".leg_tp_points="
             << format_number(sb.leg_tp_points) << "\n"
             << sym << ".leg_sl_points="
             << format_number(sb.leg_sl_points) << "\n"
             << sym << ".tp_points=" << format_number(sb.tp_points) << "\n"
             << sym << ".sl_points=" << format_number(sb.sl_points) << "\n"
             << sym << ".commission_points="
             << format_number(sb.commission_points) << "\n"
             << sym << ".signal_mode=" << sb.signal_mode << "\n"
             << sym << ".persist_prints=" << sb.persist_prints << "\n"
             << sym << ".persist_window_ms=" << sb.persist_window_ms << "\n"
             << sym << ".quote_max_age_ms=" << sb.quote_max_age_ms << "\n"
             << sym << ".slippage_buffer_points="
             << format_number(sb.slippage_buffer_points) << "\n"
             << sym << ".lead_decay_points="
             << format_number(sb.lead_decay_points) << "\n"
             << sym << ".min_hold_sec="
             << format_number(sb.min_hold_sec) << "\n"
             << sym << ".random_close_from_sec="
             << format_number(sb.random_close_from_sec) << "\n"
             << sym << ".random_close_to_sec="
             << format_number(sb.random_close_to_sec) << "\n"
             << sym << ".pair_confirm_ms="
             << format_number(sb.pair_confirm_ms) << "\n"
             << sym << ".pair_tp_money="
             << format_number(sb.pair_tp_money) << "\n"
             << sym << ".pair_sl_money="
             << format_number(sb.pair_sl_money) << "\n"
             << sym << ".exit_dev_points="
             << format_number(sb.exit_dev_points) << "\n"
             << sym << ".window=" << sb.window << "\n"
             << sym << ".pair_slots=" << sb.pair_slots << "\n"
             << sym << ".entry_order_type=" << sb.entry_order_type << "\n"
             << sym << ".entry_limit_offset_points="
             << format_number(sb.entry_limit_offset_points) << "\n"
             << sym << ".use_close_gap=" << (sb.use_close_gap ? 1 : 0) << "\n"
             << sym << ".close_gap_points="
             << format_number(sb.close_gap_points) << "\n"
             << sym << ".close_gap_start_delay_ms="
             << format_number(sb.close_gap_start_delay_ms) << "\n"
             << sym << ".exit_gap_widen_points="
             << format_number(sb.exit_gap_widen_points) << "\n"
             << sym << ".momentum_entry_points="
             << format_number(sb.momentum_entry_points) << "\n"
             << sym << ".momentum_exit_points="
             << format_number(sb.momentum_exit_points) << "\n"
             << sym << ".momentum_window_ms=" << sb.momentum_window_ms << "\n"
             << sym << ".gap_max_fast_spread_ratio="
             << format_number(sb.max_fast_spread_ratio) << "\n"
             << sym << ".gap_max_slow_spread_ratio="
             << format_number(sb.max_slow_spread_ratio) << "\n"
             << sym << ".gap_exit_max_fast_spread_ratio="
             << format_number(sb.exit_max_fast_spread_ratio) << "\n"
             << sym << ".gap_exit_max_slow_spread_ratio="
             << format_number(sb.exit_max_slow_spread_ratio) << "\n"
             << sym << ".gap_min_gap_fast_points="
             << format_number(sb.min_gap_fast_points) << "\n"
             << sym << ".gap_fast_ticks=" << sb.gap_fast_ticks << "\n"
             << sym << ".gap_min_fast_coef="
             << format_number(sb.min_fast_coef) << "\n"
             << sym << ".tp_sl_anchor=" << sb.tp_sl_anchor << "\n"
             << sym << ".broker_tp_sl_enabled="
             << (sb.broker_tp_sl_enabled ? 1 : 0) << "\n"
             << sym << ".broker_tp_pad_points="
             << format_number(sb.broker_tp_pad_points) << "\n"
             << sym << ".broker_sl_pad_points="
             << format_number(sb.broker_sl_pad_points) << "\n"
             << sym << ".breakeven_points="
             << format_number(sb.breakeven_points) << "\n"
             << sym << ".trailing_points="
             << format_number(sb.trailing_points) << "\n"
             << sym << ".trailing_step_points="
             << format_number(sb.trailing_step_points) << "\n"
             << sym << ".protect_throttle_ms="
             << sb.protect_throttle_ms << "\n"
             << sym << ".smart_close_enabled="
             << (sb.smart_close_enabled ? 1 : 0) << "\n"
             << sym << ".smart_close_slippage_pct="
             << format_number(sb.smart_close_slippage_pct) << "\n"
             << sym << ".smart_close_adjust_tpsl="
             << (sb.smart_close_adjust_tpsl ? 1 : 0) << "\n"
             << sym << ".close_after_sec=" << sb.close_after_sec << "\n"
             << sym << ".use_exit_spread_gate="
             << (sb.use_exit_spread_gate ? 1 : 0) << "\n"
             << sym << ".protect_sl_from_hold="
             << (sb.protect_sl_from_hold ? 1 : 0) << "\n";
        ++written;
    }
    if (written == 0)
        return fail("baseline has no values for the config symbols; reload it");
    file.flush();
    if (!file) return fail("write failed: " + out.string());
    if (out_path != nullptr) *out_path = out.string();
    return true;
}

std::filesystem::path find_engine_exe() {
    std::error_code ec;
    const std::filesystem::path dir(exe_dir());
    const std::filesystem::path candidates[] = {
        dir / "hft_mvp.exe",
        dir.parent_path() / "hft_mvp.exe",
        dir.parent_path() / "Release" / "hft_mvp.exe",
    };
    for (const auto& candidate : candidates)
        if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
    return {};
}

std::string quote_arg(const std::string& value) {
    std::string out = "\"";
    for (const char c : value) {
        if (c == '"') out += "\\\"";
        else out += c;
    }
    out += '"';
    return out;
}

void notice(const std::string& text) {
    g_notice = text;
    g_notice_ns = now_ns();
}

void text_colored(ImU32 color, const std::string& text) {
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s",
                       text.c_str());
}

// UI-P0 Test button. Read-only probes; never open a connection to an EA port
// (that would look like a second EA) and never send a credential.
bool tcp_v4_listener(std::uint16_t port) {
    if (port == 0) return false;
    DWORD size = 0;
    DWORD rc = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                                   TCP_TABLE_OWNER_PID_LISTENER, 0);
    if (rc != ERROR_INSUFFICIENT_BUFFER || size == 0) return false;
    std::vector<unsigned char> buf(size);
    rc = GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET,
                             TCP_TABLE_OWNER_PID_LISTENER, 0);
    if (rc != NO_ERROR) return false;
    const auto* table =
        reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const DWORD raw = table->table[i].dwLocalPort;
        const std::uint16_t host_port = static_cast<std::uint16_t>(
            ((raw & 0x000000FFu) << 8) | ((raw & 0x0000FF00u) >> 8));
        if (host_port == port) return true;
    }
    return false;
}

// Batch A1 UI-only discovery: enumerate local loopback listeners (UDP and TCP)
// so the Catalogue "Find endpoints" panel can offer real feed ports. Read-only;
// no socket is opened and no packet is sent. iphlpapi is linked into hft_ui.
struct ListenerInfo {
    std::uint16_t port = 0;
    bool udp = false;
    bool tcp = false;
};

std::vector<ListenerInfo> list_local_listeners() {
    std::vector<ListenerInfo> out;
    const auto is_loopback_or_any = [](DWORD addr) {
        // 0.0.0.0 or 127.x.x.x; 127.0.0.1 in network byte order is 0x0100007F.
        return addr == 0 || (addr & 0xFFu) == 127u;
    };
    const auto host_port = [](DWORD raw) {
        return static_cast<std::uint16_t>(((raw & 0x000000FFu) << 8) |
                                          ((raw & 0x0000FF00u) >> 8));
    };
    // UDP endpoints
    DWORD size = 0;
    if (GetExtendedUdpTable(nullptr, &size, FALSE, AF_INET,
                            UDP_TABLE_OWNER_PID, 0) ==
            ERROR_INSUFFICIENT_BUFFER &&
        size > 0) {
        std::vector<unsigned char> buf(size);
        if (GetExtendedUdpTable(buf.data(), &size, FALSE, AF_INET,
                                UDP_TABLE_OWNER_PID, 0) == NO_ERROR) {
            const auto* t =
                reinterpret_cast<const MIB_UDPTABLE_OWNER_PID*>(buf.data());
            for (DWORD i = 0; i < t->dwNumEntries; ++i) {
                if (!is_loopback_or_any(t->table[i].dwLocalAddr)) continue;
                const std::uint16_t p = host_port(t->table[i].dwLocalPort);
                if (p == 0) continue;
                bool merged = false;
                for (auto& e : out)
                    if (e.port == p) { e.udp = true; merged = true; break; }
                if (!merged) out.push_back({p, true, false});
            }
        }
    }
    // TCP listeners
    size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                            TCP_TABLE_OWNER_PID_LISTENER, 0) ==
            ERROR_INSUFFICIENT_BUFFER &&
        size > 0) {
        std::vector<unsigned char> buf(size);
        if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET,
                                TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
            const auto* t =
                reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
            for (DWORD i = 0; i < t->dwNumEntries; ++i) {
                if (!is_loopback_or_any(t->table[i].dwLocalAddr)) continue;
                const std::uint16_t p = host_port(t->table[i].dwLocalPort);
                if (p == 0) continue;
                bool merged = false;
                for (auto& e : out)
                    if (e.port == p) { e.tcp = true; merged = true; break; }
                if (!merged) out.push_back({p, false, true});
            }
        }
    }
    return out;
}

bool tcp_v4_reachable(const std::string& host, std::uint16_t port,
                      std::string* detail) {
    if (host.empty() || port == 0) {
        *detail = "host/port is empty";
        return false;
    }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        *detail = "Winsock init failed";
        return false;
    }
    hostent* he = gethostbyname(host.c_str());
    if (he == nullptr || he->h_addrtype != AF_INET || he->h_length != 4 ||
        he->h_addr_list == nullptr || he->h_addr_list[0] == nullptr) {
        *detail = "name resolution failed";
        WSACleanup();
        return false;
    }
    in_addr addr{};
    std::memcpy(&addr, he->h_addr_list[0], sizeof(addr));
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        *detail = "socket creation failed";
        WSACleanup();
        return false;
    }
    u_long nonblocking = 1;
    if (ioctlsocket(s, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        *detail = "nonblocking setup failed";
        closesocket(s);
        WSACleanup();
        return false;
    }
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr = addr;
    bool ok = false;
    const int rc = connect(s, reinterpret_cast<sockaddr*>(&sa),
                           static_cast<int>(sizeof(sa)));
    if (rc == 0) {
        ok = true;
    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set wr{};
        fd_set ex{};
        FD_ZERO(&wr);
        FD_ZERO(&ex);
        FD_SET(s, &wr);
        FD_SET(s, &ex);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 600000;
        const int sel = select(0, nullptr, &wr, &ex, &tv);
        if (sel > 0) {
            int err = 0;
            int len = sizeof(err);
            if (getsockopt(s, SOL_SOCKET, SO_ERROR,
                           reinterpret_cast<char*>(&err), &len) == 0)
                ok = (err == 0);
        }
    }
    closesocket(s);
    WSACleanup();
    *detail = ok ? "TCP connect ok; TLS and FIX logon not tested"
                 : "TCP connect failed or timed out";
    return ok;
}

// Real TLS + FIX Logon against the profile, IN-PROCESS (same TlsSocket +
// FixCodec the engine uses). No trading session is opened; the frame is sent
// once and the server's reply (35=A ok / 35=5 … 58=<reason>) is returned.
// This avoids the child-process/probe-exe fragility that made every account
// "fail" regardless of validity.
bool run_fix_logon_probe(const CTradeProfile& p, std::string* out,
                         bool* ok) {
    out->clear();
    *ok = false;
    // Mirror everything to state/fix_probe.log so the outcome can be inspected
    // even if the UI widget is not visible (and to self-diagnose).
    std::ofstream log("state/fix_probe.log", std::ios::trunc);
    const auto note = [&](const std::string& s) {
        *out += s;
        if (log) log << s << "\n";
    };
    note("target " + p.host + ":" + std::to_string(p.port) +
         " sender=" + p.sender_comp_id + " sub=" + p.sender_sub_id +
         " user=" + p.username + " pw=" +
         (p.password.empty() ? "missing" : "present"));
    if (p.host.empty() || p.port == 0) {
        note("host/port not set");
        return false;
    }
    hft::TlsSocket tls;
    std::string terr;
    if (!tls.connect(p.host, static_cast<std::uint16_t>(p.port),
                     hft::TlsVersion::Tls12, &terr)) {
        note("TLS FAIL (" + terr + ")");
        return false;
    }
    note("TLS OK; logon sent");
    // FIX Logon field order must match what cServer expects (same as the
    // engine's FixMarketDataSession::header): 35,34,49,50,52,56,57 then
    // 98,108,141,553,554. Wrong order -> "Tag specified out of required order".
    char ts[32];
    {
        const std::time_t t = std::time(nullptr);
        std::tm g{};
        gmtime_s(&g, &t);
        std::snprintf(ts, sizeof(ts), "%04d%02d%02d-%02d:%02d:%02d",
                      g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour,
                      g.tm_min, g.tm_sec);
    }
    std::vector<std::string> f = {
        "35=A", "34=1", "49=" + p.sender_comp_id,
        "50=" + p.sender_sub_id, std::string("52=") + ts,
        "56=" + p.target_comp_id, "57=" + p.sender_sub_id,
        "98=0", "108=30", "141=Y"};
    if (!p.username.empty()) f.push_back("553=" + p.username);
    if (!p.password.empty()) f.push_back("554=" + p.password);
    const std::string frame = hft::FixCodec::encode_frame("FIX.4.4", f);
    if (!tls.send_all(frame.data(), frame.size())) {
        note("LOGON send failed");
        return false;
    }
    hft::FixCodec codec;
    char buf[4096];
    const DWORD deadline = GetTickCount() + 4000;
    for (;;) {
        if (GetTickCount() > deadline) {
            note("LOGON TIMEOUT (no reply in 4 s)");
            tls.close();
            return true;
        }
        const int n = tls.recv(buf, sizeof(buf));
        if (n < 0) {
            note("connection closed before a FIX reply");
            tls.close();
            return true;
        }
        if (n == 0) {
            Sleep(50);
            continue;
        }
        std::vector<std::string> frames;
        codec.extract_frames(buf, static_cast<std::size_t>(n), frames);
        for (const auto& fr : frames) {
            std::string shown = fr;
            std::size_t q = shown.find("554=");
            if (q != std::string::npos) {
                std::size_t e = shown.find('\x01', q);
                if (e == std::string::npos) e = shown.size();
                shown.replace(q, e - q, "554=***");
            }
            if (fr.find("35=A") != std::string::npos) {
                *ok = true;
                note("LOGON OK (server 35=A).\n" + shown);
                tls.close();
                return true;
            }
            if (fr.find("35=5") != std::string::npos ||
                fr.find("35=3") != std::string::npos) {
                note("LOGON REJECTED.\n" + shown);
                tls.close();
                return true;
            }
        }
    }
}

// --- Async wrapper: run the probe off the UI thread -------------------------
std::mutex                  g_fixlog_mu;
std::atomic<bool>           g_fixlog_running{false};
std::atomic<bool>           g_fixlog_done{false};
bool                        g_fixlog_ok = false;
std::string                 g_fixlog_out;
std::thread                 g_fixlog_thread;

void start_fix_logon_probe(const CTradeProfile& p) {
    if (g_fixlog_running.load()) return; // one at a time
    {
        std::lock_guard<std::mutex> lk(g_fixlog_mu);
        g_fixlog_out.clear();
        g_fixlog_ok = false;
        g_fixlog_done = false;
    }
    g_fixlog_running = true;
    if (g_fixlog_thread.joinable()) g_fixlog_thread.join();
    g_fixlog_thread = std::thread([p]() {
        std::string out;
        bool ok = false;
        run_fix_logon_probe(p, &out, &ok);
        {
            std::lock_guard<std::mutex> lk(g_fixlog_mu);
            g_fixlog_out = std::move(out);
            g_fixlog_ok = ok;
            g_fixlog_done = true;
        }
        g_fixlog_running = false;
    });
}

// Poll from the draw loop: move a finished probe's result into the UI state.
void poll_fix_logon_probe() {
    if (!g_fixlog_done.load()) return;
    std::lock_guard<std::mutex> lk(g_fixlog_mu);
    if (!g_fixlog_done.load()) return; // re-check under lock
    g_ct_probe_state = g_fixlog_ok ? 1 : 3;
    g_ct_probe_text =
        g_fixlog_ok ? "FIX logon OK (server accepted 35=A)"
                    : "FIX logon failed (see output)";
    g_ct_probe_detail = g_fixlog_out;
    g_fixlog_done = false;
}


bool env_present(const char* name) {
    char* v = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&v, &len, name) != 0) return false;
    const bool present = v != nullptr && v[0] != '\0';
    std::free(v);
    return present;
}

bool env_is_one(const char* name) {
    char* v = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&v, &len, name) != 0) return false;
    const bool one = v != nullptr && v[0] == '1';
    std::free(v);
    return one;
}

// The engine writes its startup diagnostics to the UI-owned log. When it exits
// non-zero, surface the FATAL line in the panel so "START did nothing" is not
// mistaken for a UI failure.
std::string last_fatal_line(const std::string& path) {
    if (path.empty()) return {};
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::string line;
    std::string fatal;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find("FATAL") != std::string::npos) fatal = line;
    }
    return fatal;
}

// Pre-START mirror of the engine's MP-03 guard. Returns an actionable block
// message, or an empty string when the launch may proceed.
std::string ea_auth_start_block(const std::string& mode,
                                const std::string& host,
                                const std::string& order_venue) {
    if (!hft::ea_live_auth_missing(mode, host, order_venue,
                                   env_present("EA_AUTH_TOKEN"),
                                   env_is_one("EA_ALLOW_NO_AUTH")))
        return {};
    return "LIVE EA venue needs EA_AUTH_TOKEN (set it in the environment that "
           "launches hft_ui.exe, matching the EA InpAuthToken), or set "
           "EA_ALLOW_NO_AUTH=1 explicitly. For demo testing, use a demo "
           "host/profile (e.g. the Demo cTrade profile).";
}

void poll_child() {
    if (g_child.process == nullptr) {
        g_child.running = false;
        return;
    }
    DWORD code = 0;
    if (GetExitCodeProcess(g_child.process, &code) == FALSE) return;
    if (code == STILL_ACTIVE) {
        g_child.running = true;
        return;
    }
    char status[96] = {};
    std::snprintf(status, sizeof(status), "engine exited (code %lu)",
                  static_cast<unsigned long>(code));
    g_child.running = false;
    g_child.exit_code = code;
    g_child.status = status;
    g_child.fatal = code != 0 ? last_fatal_line(g_child.log_path)
                              : std::string{};
    CloseHandle(g_child.process);
    g_child.process = nullptr;
}

void select_mt5(const std::string& name) {
    g_mt5_probe_state = 0;
    g_mt5_probe_text.clear();
    for (const auto& p : g_mt5) {
        if (p.name == name) {
            g_mt5_edit.p = p;
            g_mt5_edit.original = p.name;
            g_mt5_edit.is_new = false;
            g_mt5_edit.active = true;
            return;
        }
    }
    g_mt5_edit.active = false;
}

void select_mt4(const std::string& name) {
    for (const auto& p : g_mt4) {
        if (p.name == name) {
            g_mt4_edit.p = p;
            g_mt4_edit.original = p.name;
            g_mt4_edit.is_new = false;
            g_mt4_edit.active = true;
            return;
        }
    }
    g_mt4_edit.active = false;
}

void select_ctrade(const std::string& name) {
    g_ct_probe_state = 0;
    g_ct_probe_text.clear();
    for (const auto& p : g_ctrade) {
        if (p.name == name) {
            g_ctrade_edit.p = p;
            g_ctrade_edit.original = p.name;
            g_ctrade_edit.is_new = false;
            g_ctrade_edit.active = true;
            return;
        }
    }
    g_ctrade_edit.active = false;
}

void new_mt5() {
    g_mt5_probe_state = 0;
    g_mt5_probe_text.clear();
    g_mt5_edit.p = Mt5Profile{};
    g_mt5_edit.p.name = next_mt5_name(g_mt5);
    g_mt5_edit.original.clear();
    g_mt5_edit.is_new = true;
    g_mt5_edit.active = true;
}

void new_mt4() {
    g_mt4_edit.p = Mt4Profile{};
    g_mt4_edit.p.name = next_mt4_name(g_mt4);
    g_mt4_edit.original.clear();
    g_mt4_edit.is_new = true;
    g_mt4_edit.active = true;
}

void new_ctrade() {
    g_ct_probe_state = 0;
    g_ct_probe_text.clear();
    g_ctrade_edit.p = CTradeProfile{};
    g_ctrade_edit.p.name = next_ctrade_name(g_ctrade);
    g_ctrade_edit.original.clear();
    g_ctrade_edit.is_new = true;
    g_ctrade_edit.active = true;
}

void ensure_strategy_names(ConnectionsPrefs& prefs) {
    const auto has_mt5 = [&](const std::string& name) {
        return std::any_of(g_mt5.begin(), g_mt5.end(),
                           [&](const Mt5Profile& p) {
                               return p.name == name;
                           });
    };
    const auto has_mt4 = [&](const std::string& name) {
        return std::any_of(g_mt4.begin(), g_mt4.end(),
                           [&](const Mt4Profile& p) {
                               return p.name == name;
                           });
    };
    const auto has_ctrade = [&](const std::string& name) {
        return std::any_of(g_ctrade.begin(), g_ctrade.end(),
                           [&](const CTradeProfile& p) {
                               return p.name == name;
                           });
    };
    const std::string first_mt5 =
        g_mt5.empty() ? std::string() : g_mt5.front().name;
    std::string second_mt5 = first_mt5;
    for (const auto& p : g_mt5)
        if (p.name != first_mt5) {
            second_mt5 = p.name;
            break;
        }
    const std::string first_ctrade =
        g_ctrade.empty() ? std::string() : g_ctrade.front().name;

    if (!has_mt5(prefs.mt5_profile_a)) {
        prefs.mt5_profile_a = first_mt5;
        prefs.dirty = true;
    }
    if (!has_mt5(prefs.mt5_profile_b)) {
        prefs.mt5_profile_b = second_mt5;
        prefs.dirty = true;
    }
    if (!has_ctrade(prefs.ctrade_profile)) {
        prefs.ctrade_profile = first_ctrade;
        prefs.dirty = true;
    }

    const std::string first_mt4 =
        g_mt4.empty() ? std::string() : g_mt4.front().name;
    std::string second_mt4 = first_mt4;
    for (const auto& p : g_mt4)
        if (p.name != first_mt4) {
            second_mt4 = p.name;
            break;
        }
    if (!has_mt4(prefs.mt4_profile_a)) {
        prefs.mt4_profile_a = first_mt4;
        prefs.dirty = true;
    }
    if (!has_mt4(prefs.mt4_profile_b)) {
        prefs.mt4_profile_b = second_mt4;
        prefs.dirty = true;
    }
}

bool mt5_dirty() {
    if (!g_mt5_edit.active) return false;
    if (g_mt5_edit.is_new) return true;
    for (const auto& p : g_mt5) {
        if (p.name != g_mt5_edit.original) continue;
        const auto& d = g_mt5_edit.p;
        return p.name != d.name || p.login != d.login ||
               p.password != d.password || p.server != d.server ||
               p.feeder_port != d.feeder_port ||
               p.executor_port != d.executor_port;
    }
    return true;
}

bool mt4_dirty() {
    if (!g_mt4_edit.active) return false;
    if (g_mt4_edit.is_new) return true;
    for (const auto& p : g_mt4) {
        if (p.name != g_mt4_edit.original) continue;
        const auto& d = g_mt4_edit.p;
        return p.name != d.name || p.login != d.login ||
               p.password != d.password || p.server != d.server ||
               p.feeder_port != d.feeder_port ||
               p.executor_port != d.executor_port;
    }
    return true;
}

bool ctrade_dirty() {
    if (!g_ctrade_edit.active) return false;
    if (g_ctrade_edit.is_new) return true;
    for (const auto& p : g_ctrade) {
        if (p.name != g_ctrade_edit.original) continue;
        const auto& d = g_ctrade_edit.p;
        return p.name != d.name || p.host != d.host || p.port != d.port ||
               p.password != d.password ||
               p.sender_comp_id != d.sender_comp_id ||
               p.target_comp_id != d.target_comp_id ||
               p.sender_sub_id != d.sender_sub_id ||
               p.username != d.username || p.use_ssl != d.use_ssl;
    }
    return true;
}

const Mt5Profile* find_mt5(const std::string& name) {
    for (const auto& p : g_mt5)
        if (p.name == name) return &p;
    return nullptr;
}

const Mt4Profile* find_mt4(const std::string& name) {
    for (const auto& p : g_mt4)
        if (p.name == name) return &p;
    return nullptr;
}

const CTradeProfile* find_ctrade(const std::string& name) {
    for (const auto& p : g_ctrade)
        if (p.name == name) return &p;
    return nullptr;
}

bool icontains(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool same = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            const auto a = static_cast<unsigned char>(hay[i + j]);
            const auto b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                same = false;
                break;
            }
        }
        if (same) return true;
    }
    return false;
}

std::string catalogue_file_path() {
    return state_dir() + "\\connection_catalogue.txt";
}

void load_catalogue_state() {
    if (g_catalogue_loaded) return;
    g_catalogue_loaded = true;
    g_catalogue_path = catalogue_file_path();
    std::string error;
    if (!catalogue_load(g_catalogue_path, g_catalogue, &error)) {
        g_catalogue.clear();
        notice("Catalogue load failed: " + error);
    }
}

void persist_catalogue(const std::string& success_text) {
    std::string error;
    if (catalogue_save(g_catalogue_path, g_catalogue, &error))
        notice(success_text);
    else
        notice(success_text + " - save failed: " + error);
}

ConnectionKind kind_from_index(int index) {
    if (index == 1) return ConnectionKind::CTrade;
    if (index == 2) return ConnectionKind::Fix44;
    if (index == 3) return ConnectionKind::Mt4;
    if (index == 4) return ConnectionKind::CTrader;
    if (index == 5) return ConnectionKind::Feed;
    return ConnectionKind::Mt5;
}

int kind_index(ConnectionKind kind) {
    if (kind == ConnectionKind::CTrade) return 1;
    if (kind == ConnectionKind::Fix44) return 2;
    if (kind == ConnectionKind::Mt4) return 3;
    if (kind == ConnectionKind::CTrader) return 4;
    if (kind == ConnectionKind::Feed) return 5;
    return 0;
}

const char* kind_ui_name(ConnectionKind kind) {
    if (kind == ConnectionKind::CTrade) return "cTrade";
    if (kind == ConnectionKind::Fix44) return "FIX 4.4";
    if (kind == ConnectionKind::Mt4) return "MT4";
    if (kind == ConnectionKind::CTrader) return "cTrader";
    if (kind == ConnectionKind::Feed) return "Feed";
    return "MT5";
}

const DiscoveredServer* selected_server_const() {
    if (g_cat_selected_key.empty()) return nullptr;
    return catalogue_find(g_catalogue, g_cat_selected_key);
}

void fill_cat_form(const DiscoveredServer& entry) {
    std::snprintf(g_cat_server, sizeof(g_cat_server), "%s",
                  entry.server.c_str());
    std::snprintf(g_cat_host, sizeof(g_cat_host), "%s", entry.host.c_str());
    std::snprintf(g_cat_note, sizeof(g_cat_note), "%s", entry.note.c_str());
    g_cat_port = static_cast<int>(entry.port);
    g_cat_kind = kind_index(entry.kind);
    g_cat_trade = entry.trade_discovery;
}

DiscoveredServer cat_form_entry() {
    DiscoveredServer entry;
    entry.server = trim_copy(g_cat_server);
    entry.host = trim_copy(g_cat_host);
    entry.port = static_cast<std::uint16_t>(
        g_cat_port <= 0 ? 0 : (g_cat_port > 65535 ? 65535 : g_cat_port));
    entry.kind = kind_from_index(g_cat_kind);
    entry.trade_discovery = g_cat_trade;
    entry.note = trim_copy(g_cat_note);
    entry.source = "manual";
    return entry;
}

bool mt5_editor_has_work() {
    if (!g_mt5_edit.active) return false;
    if (!g_mt5_edit.is_new) return mt5_dirty();
    const Mt5Profile& p = g_mt5_edit.p;
    return !(p.login.empty() && p.password.empty() && p.server.empty() &&
             p.feeder_port == 20003 && p.executor_port == 21003 &&
             p.name == next_mt5_name(g_mt5));
}

bool mt4_editor_has_work() {
    if (!g_mt4_edit.active) return false;
    if (!g_mt4_edit.is_new) return mt4_dirty();
    const Mt4Profile& p = g_mt4_edit.p;
    return !(p.login.empty() && p.password.empty() && p.server.empty() &&
             p.feeder_port == 20004 && p.executor_port == 21004 &&
             p.name == next_mt4_name(g_mt4));
}

bool ctrade_editor_has_work() {
    if (!g_ctrade_edit.active) return false;
    if (!g_ctrade_edit.is_new) return ctrade_dirty();
    const CTradeProfile& p = g_ctrade_edit.p;
    return !(p.host == "demo.cfixapi.com" && p.port == 5201 &&
             !p.use_ssl && p.password.empty() && p.sender_comp_id.empty() &&
             p.target_comp_id == "cServer" && p.sender_sub_id == "QUOTE" &&
             p.name == next_ctrade_name(g_ctrade));
}

const Mt5Profile* matching_mt5(const DiscoveredServer& entry) {
    for (const auto& p : g_mt5) {
        if (p.name == entry.server || p.server == entry.server)
            return &p;
        if (!entry.host.empty() &&
            (p.server == entry.host || p.name == entry.host))
            return &p;
    }
    return nullptr;
}

const Mt4Profile* matching_mt4(const DiscoveredServer& entry) {
    for (const auto& p : g_mt4) {
        if (p.name == entry.server || p.server == entry.server)
            return &p;
        if (!entry.host.empty() &&
            (p.server == entry.host || p.name == entry.host))
            return &p;
    }
    return nullptr;
}

const CTradeProfile* matching_ctrade(const DiscoveredServer& entry) {
    for (const auto& p : g_ctrade) {
        if (p.name == entry.server || p.host == entry.host ||
            p.host == entry.server)
            return &p;
    }
    return nullptr;
}

void reload_lists(ConnectionsPrefs& prefs) {
    std::string err_mt5;
    std::string err_mt4;
    std::string err_ctrade;
    g_mt5 = g_store.mt5_profiles(&err_mt5);
    g_mt4 = g_store.mt4_profiles(&err_mt4);
    g_ctrade = g_store.ctrade_profiles(&err_ctrade);
    ensure_strategy_names(prefs);
    if (!err_mt5.empty()) notice(err_mt5);
    else if (!err_mt4.empty()) notice(err_mt4);
    else if (!err_ctrade.empty()) notice(err_ctrade);
}

void init_state(ConnectionsPrefs& prefs) {
    if (g_ready) return;
    reload_lists(prefs);
    if (!prefs.mt5_profile_a.empty()) select_mt5(prefs.mt5_profile_a);
    if (!g_mt5_edit.active) {
        if (g_mt5.empty()) new_mt5();
        else select_mt5(g_mt5.front().name);
    }
    if (!prefs.ctrade_profile.empty()) select_ctrade(prefs.ctrade_profile);
    if (!g_ctrade_edit.active) {
        if (g_ctrade.empty()) new_ctrade();
        else select_ctrade(g_ctrade.front().name);
    }
    if (!prefs.mt4_profile_a.empty()) select_mt4(prefs.mt4_profile_a);
    if (!g_mt4_edit.active) {
        if (g_mt4.empty()) new_mt4();
        else select_mt4(g_mt4.front().name);
    }
    load_catalogue_state();
    g_ready = true;
}

void field_label(const char* label) {
    ImGui::TextDisabled("%s", label);
}

void input_text_field(const char* label, const char* id, std::string& value) {
    field_label(label);
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText(id, &value);
    ImGui::Spacing();
}

void input_password_field(const char* label, const char* id,
                          const char* clear_id, std::string& value) {
    field_label(label);
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText(id, &value, ImGuiInputTextFlags_Password);
    if (value.empty()) {
        text_colored(kWarn, "empty - not stored on this PC");
    } else {
        text_colored(kPositive, "stored (DPAPI, masked)");
        ImGui::SameLine();
        if (ImGui::SmallButton(clear_id)) value.clear();
    }
    ImGui::Spacing();
}

void input_port_field(const char* label, const char* id,
                      std::uint16_t& port) {
    field_label(label);
    int value = static_cast<int>(port);
    // Five digits plus the InputInt +/- buttons; a fixed 130 px clipped
    // "20005" to "2000:" once the font grew at 150%.
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.6f +
                            ImGui::GetStyle().FramePadding.x * 2.0f +
                            40.0f);
    if (ImGui::InputInt(id, &value)) {
        value = value < 1 ? 1 : (value > 65535 ? 65535 : value);
        port = static_cast<std::uint16_t>(value);
    }
    ImGui::Spacing();
}

std::string catalogue_status_text(const DiscoveredServer& entry) {
    if (entry.kind == ConnectionKind::Mt5) {
        const Mt5Profile* match = matching_mt5(entry);
        if (match == nullptr)
            return entry.host.empty() ? "MT5 LABEL" : "MT5 ROUTE";
        return check_mt5_trade_readiness(*match).ready
                   ? "MT5 PROFILE READY"
                   : "MT5 PROFILE BLOCKED";
    }
    if (entry.kind == ConnectionKind::CTrade) {
        const CTradeProfile* match = matching_ctrade(entry);
        if (match == nullptr)
            return (entry.host.empty() || entry.port == 0)
                       ? "CTRADE LABEL"
                       : "CTRADE ROUTE";
        return check_ctrade_trade_readiness(*match).ready
                   ? "CTRADE PROFILE READY"
                   : "CTRADE PROFILE BLOCKED";
    }
    if (entry.kind == ConnectionKind::Mt4) {
        const Mt4Profile* match = matching_mt4(entry);
        if (match == nullptr)
            return entry.host.empty() ? "MT4 LABEL" : "MT4 ROUTE";
        return check_mt4_trade_readiness(*match).ready
                   ? "MT4 PROFILE READY"
                   : "MT4 PROFILE BLOCKED";
    }
    return "FIX 4.4 DEFERRED";
}

ImU32 catalogue_status_color(const std::string& text) {
    if (text.find("READY") != std::string::npos) return kPositive;
    if (text.find("BLOCKED") != std::string::npos) return kNegative;
    if (text.find("ROUTE") != std::string::npos) return kWarn;
    return kMutedFg;
}

void clear_cat_form() {
    g_cat_server[0] = '\0';
    g_cat_host[0] = '\0';
    g_cat_note[0] = '\0';
    g_cat_port = 0;
    g_cat_kind = 0;
    g_cat_trade = false;
    g_cat_selected_key.clear();
}

void check_catalogue_entry(const DiscoveredServer& entry) {
    std::string label = entry.server.empty() ? entry.host : entry.server;
    if (label.empty()) label = "(unnamed)";
    std::string text = "CHECK " + label + " | ";
    if (entry.kind == ConnectionKind::Mt5) {
        const Mt5Profile* match = matching_mt5(entry);
        if (match != nullptr) {
            text += trade_readiness_text(check_mt5_trade_readiness(*match));
        } else {
            text += "BLOCKED | no saved MT5 profile matches this server; ";
            text += entry.host.empty() ? "no host route"
                                      : "route " + entry.host + ":" +
                                            std::to_string(entry.port);
            text += " | deferred: live terminal attach; Trades Discovery "
                    "is a terminal toggle";
        }
    } else if (entry.kind == ConnectionKind::Mt4) {
        const Mt4Profile* match = matching_mt4(entry);
        if (match != nullptr) {
            text += trade_readiness_text(check_mt4_trade_readiness(*match));
        } else {
            text += "BLOCKED | no saved MT4 profile matches this server; ";
            text += entry.host.empty() ? "no host route"
                                      : "route " + entry.host + ":" +
                                            std::to_string(entry.port);
            text += " | deferred: live terminal attach; EA DLL imports";
        }
    } else if (entry.kind == ConnectionKind::CTrade) {
        const CTradeProfile* match = matching_ctrade(entry);
        if (match != nullptr) {
            text += trade_readiness_text(check_ctrade_trade_readiness(*match));
        } else {
            text += "BLOCKED | no saved cTrade profile matches this host; ";
            text += "deferred: live FIX logon and Trades Discovery";
        }
    } else {
        text += "DEFERRED | FIX 4.4 profiles are postponed in this build";
    }
    g_cat_probe = text;
}

void ping_catalogue_entry(const DiscoveredServer& entry) {
    if (entry.host.empty() || entry.port == 0) {
        g_cat_probe = "PING " + (entry.server.empty() ? entry.host : entry.server) +
                      " | BLOCKED | no host:port to probe";
        notice("Catalogue entry has no host:port to ping.");
        return;
    }
    const PingResult result = tcp_ping(entry.host, entry.port, 500);
    const std::string key = catalogue_key(entry.server, entry.host, entry.port);
    for (auto& row : g_catalogue) {
        if (catalogue_key(row.server, row.host, row.port) == key) {
            row.latency_ms = result.ok ? result.latency_ms : -1.0;
            break;
        }
    }
    g_cat_probe = "PING " + entry.host + ":" +
                  std::to_string(static_cast<unsigned>(entry.port)) + " | " +
                  result.text;
    notice("TCP connect probe only (no payload). Latency is session-only and "
           "never written to the catalogue file.");
}

void ping_local_ea_ports() {
    if (g_mt5.empty()) {
        g_cat_probe = "LOCAL EA | no saved MT5 profiles";
        notice("Save an MT5 profile first.");
        return;
    }
    std::string text = "LOCAL EA (127.0.0.1 conf)";
    int reachable = 0;
    int total = 0;
    for (const auto& profile : g_mt5) {
        const PingResult feeder = tcp_ping("127.0.0.1", profile.feeder_port, 300);
        const PingResult executor =
            tcp_ping("127.0.0.1", profile.executor_port, 300);
        total += 2;
        if (feeder.ok) ++reachable;
        if (executor.ok) ++reachable;
        text += " | " + profile.name + " F " +
                std::to_string(static_cast<unsigned>(profile.feeder_port)) +
                (feeder.ok ? " up" : " down") + " E " +
                std::to_string(static_cast<unsigned>(profile.executor_port)) +
                (executor.ok ? " up" : " down");
    }
    g_cat_probe = text;
    notice("Local EA listeners reachable: " + std::to_string(reachable) + "/" +
           std::to_string(total) +
           ". TCP connect only, no payload; this is not a broker check.");
}

bool use_catalogue_entry(const DiscoveredServer& entry) {
    if (entry.kind == ConnectionKind::Fix44) {
        notice("FIX 4.4 profiles are postponed; there is no form to prefill.");
        return false;
    }
    std::string error;
    if (entry.kind == ConnectionKind::Mt5) {
        if (mt5_editor_has_work()) {
            notice("MT5 editor has unsaved changes. Save, delete or press "
                   "+ New before Use.");
            return false;
        }
        if (g_mt5_edit.is_new) g_mt5_edit.p.name.clear();
        if (!prefill_mt5_from_server(g_mt5_edit.p, entry, &error)) {
            notice("Use failed: " + error);
            return false;
        }
        g_mt5_edit.active = true;
        g_open_tab = 1;
        notice("MT5 form prefilled from " + entry.server +
               ". Ports, login and password were not touched.");
        return true;
    }
    if (entry.kind == ConnectionKind::Mt4) {
        if (mt4_editor_has_work()) {
            notice("MT4 editor has unsaved changes. Save, delete or press "
                   "+ New before Use.");
            return false;
        }
        if (g_mt4_edit.is_new) g_mt4_edit.p.name.clear();
        if (!prefill_mt4_from_server(g_mt4_edit.p, entry, &error)) {
            notice("Use failed: " + error);
            return false;
        }
        g_mt4_edit.active = true;
        g_open_tab = 3;
        notice("MT4 form prefilled from " + entry.server +
               ". Ports, login and password were not touched.");
        return true;
    }
    if (ctrade_editor_has_work()) {
        notice("cTrade editor has unsaved changes. Save, delete or press "
               "+ New before Use.");
        return false;
    }
    if (g_ctrade_edit.is_new) g_ctrade_edit.p.name.clear();
    if (!prefill_ctrade_from_server(g_ctrade_edit.p, entry, &error)) {
        notice("Use failed: " + error);
        return false;
    }
    g_ctrade_edit.active = true;
    g_open_tab = 2;
    notice("cTrade form prefilled from " +
           (entry.host.empty() ? entry.server : entry.host) +
           ". Comp IDs and password were not touched.");
    return true;
}

void catalogue_add_from_form() {
    DiscoveredServer entry = cat_form_entry();
    if (entry.server.empty() && entry.host.empty()) {
        notice("Catalogue entry needs a server label or a host.");
        return;
    }
    const std::string key = catalogue_key(entry.server, entry.host, entry.port);
    std::string error;
    bool added = false;
    if (!catalogue_upsert(g_catalogue, entry, &added, &error)) {
        notice("Catalogue add failed: " + error);
        return;
    }
    g_cat_selected_key = key;
    if (const DiscoveredServer* saved = selected_server_const())
        fill_cat_form(*saved);
    persist_catalogue(added ? "Catalogue entry added: " + key
                            : "Catalogue entry updated: " + key);
}

void catalogue_update_selected() {
    if (g_cat_selected_key.empty()) {
        notice("Select a catalogue row first.");
        return;
    }
    DiscoveredServer replacement = cat_form_entry();
    if (replacement.server.empty() && replacement.host.empty()) {
        notice("Catalogue entry needs a server label or a host.");
        return;
    }
    const std::string old_key = g_cat_selected_key;
    const std::string new_key =
        catalogue_key(replacement.server, replacement.host, replacement.port);
    if (new_key != old_key &&
        catalogue_find(g_catalogue, new_key) != nullptr) {
        notice("Another catalogue entry already uses " + new_key + ".");
        return;
    }

    DiscoveredServer old;
    bool have_old = false;
    for (auto it = g_catalogue.begin(); it != g_catalogue.end(); ++it) {
        if (catalogue_key(it->server, it->host, it->port) != old_key) continue;
        old = *it;
        have_old = true;
        g_catalogue.erase(it);
        break;
    }
    if (!have_old) {
        notice("Selected catalogue row is gone; add a new entry.");
        g_cat_selected_key.clear();
        return;
    }
    bool added = false;
    std::string error;
    if (!catalogue_upsert(g_catalogue, replacement, &added, &error)) {
        g_catalogue.push_back(old);
        notice("Catalogue update failed: " + error);
        return;
    }
    g_cat_selected_key = new_key;
    if (const DiscoveredServer* saved = selected_server_const())
        fill_cat_form(*saved);
    persist_catalogue("Catalogue entry updated: " + new_key);
}

void catalogue_delete_selected() {
    if (g_cat_selected_key.empty()) {
        notice("Select a catalogue row first.");
        return;
    }
    const std::string gone = g_cat_selected_key;
    if (!catalogue_remove(g_catalogue, gone)) {
        notice("Selected catalogue row is gone.");
        clear_cat_form();
        return;
    }
    clear_cat_form();
    persist_catalogue("Catalogue entry deleted: " + gone);
}

// Parameterised server analyser. It used to live only inside the Catalogue
// sub-tab; the MT5 and MT4 sub-tabs now host their own copy so an operator
// configures a terminal and imports its server list in the same place.
void draw_server_analyzer(const char* title, ConnectionKind kind,
                          char* path_buf, std::size_t path_len,
                          std::string& status, const char* id_suffix,
                          bool observer) {
    section_label(title);
    if (kind == ConnectionKind::Mt4)
        ImGui::TextDisabled(
            "Reads an MT4 server list (servers.ini or a *.srv export), bounded "
            "to 8 MiB. Numeric keys such as Server0=/Address0= are understood. "
            "Account/login/password leaves are refused.");
    else
        ImGui::TextDisabled(
            "Reads a bounded MT5 server export (8 MiB) and keeps only "
            "host-shaped or server-label strings. Account/login/password/"
            "secret/token leaves are refused. Credential fields are never "
            "extracted, shown or stored.");
    ImGui::TextDisabled(
        "An encoded/opaque terminal file can yield 0 rows; use an exported "
        "INI/text list or add rows manually.");

    char path_id[48];
    char scan_id[48];
    char clear_id[48];
    std::snprintf(path_id, sizeof(path_id), "##scan_path_%s", id_suffix);
    std::snprintf(scan_id, sizeof(scan_id), "Analyze##scan_%s", id_suffix);
    std::snprintf(clear_id, sizeof(clear_id), "Clear scan##clear_%s",
                  id_suffix);

    ImGui::SetNextItemWidth(-190.0f);
    ImGui::InputTextWithHint(path_id,
                             kind == ConnectionKind::Mt4
                                 ? "path to servers.ini or a .srv file"
                                 : "path to servers.dat or servers.ini",
                             path_buf, path_len);
    ImGui::SameLine();
    ImGui::BeginDisabled(observer || path_buf[0] == '\0');
    if (ImGui::Button(scan_id, ImVec2(90.0f, 0.0f))) {
        ServerScan scan;
        std::string error;
        if (!scan_server_file(std::string(path_buf), kind, scan, &error)) {
            status = "Analyze failed: " + error;
            notice("Analyze failed: " + error);
        } else {
            std::size_t added = 0;
            std::size_t updated = 0;
            for (const auto& found : scan.servers) {
                bool is_new = false;
                std::string add_error;
                if (!catalogue_upsert(g_catalogue, found, &is_new,
                                       &add_error)) {
                    status = "Analyze stopped: " + add_error;
                    break;
                }
                if (is_new) ++added;
                else ++updated;
            }
            status =
                "Analyzed " + std::to_string(scan.servers.size()) +
                " candidate(s), " + std::to_string(added) + " new, " +
                std::to_string(updated) + " updated; bytes=" +
                std::to_string(static_cast<unsigned long long>(
                    scan.bytes_read)) +
                (scan.binary ? " binary=yes" : " binary=no") +
                (scan.truncated ? " entry-cap-hit" : "");
            persist_catalogue(status);
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(clear_id, ImVec2(95.0f, 0.0f))) {
        path_buf[0] = '\0';
        status.clear();
    }
    if (!status.empty()) ImGui::TextWrapped("%s", status.c_str());
}

void draw_catalogue_form(bool observer) {
    const bool have_selection = selected_server_const() != nullptr;
    section_label("CATALOGUE ENTRY");
    ImGui::BeginDisabled(observer);
    if (ImGui::Button("New blank##cat_new")) clear_cat_form();
    ImGui::SameLine();
    if (have_selection) {
        ImGui::TextDisabled("selected:");
        ImGui::SameLine();
        ImGui::TextUnformatted(g_cat_selected_key.c_str());
    } else {
        ImGui::TextDisabled("no row selected - Add creates a new entry");
    }

    ImGui::Spacing();
    ImGui::TextDisabled("Server label");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##cat_server", "e.g. TradeQuo-Demo",
                             g_cat_server, sizeof(g_cat_server));
    ImGui::TextDisabled("Host (bare network name; no scheme, path or port)");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##cat_host", "e.g. live.tradequo.com", g_cat_host,
                             sizeof(g_cat_host));
    ImGui::SetNextItemWidth(140.0f);
    ImGui::InputInt("##cat_port", &g_cat_port);
    ImGui::SameLine();
    ImGui::TextDisabled("Port (0 = unknown)");
    ImGui::Spacing();
    ImGui::SetNextItemWidth(170.0f);
    ImGui::Combo("##cat_kind", &g_cat_kind,
                 "MT5\0cTrade\0FIX 4.4\0MT4\0cTrader\0Feed\0");
    ImGui::SameLine();
    ImGui::Checkbox("Trades Discovery hint", &g_cat_trade);
    ImGui::SameLine();
    ImGui::TextDisabled("(explicit source flag only)");
    ImGui::TextDisabled("Note");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##cat_note", "no account, login or secret text",
                             g_cat_note, sizeof(g_cat_note));

    ImGui::Spacing();
    if (ImGui::Button("Add / upsert##cat_add", ImVec2(130.0f, 0.0f)))
        catalogue_add_from_form();
    ImGui::SameLine();
    if (ImGui::Button("Update selected##cat_update", ImVec2(150.0f, 0.0f)))
        catalogue_update_selected();
    ImGui::SameLine();
    ImGui::BeginDisabled(!have_selection);
    if (ImGui::Button("Delete selected##cat_del", ImVec2(145.0f, 0.0f)))
        g_cat_delete_requested = true;
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::BeginDisabled(!have_selection);
    if (ImGui::Button("Use selected##cat_use", ImVec2(120.0f, 0.0f))) {
        if (const DiscoveredServer* current = selected_server_const())
            use_catalogue_entry(*current);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Prefill the MT5 or cTrade form. Refuses when the "
                          "editor has unsaved fields.");
    ImGui::SameLine();
    if (ImGui::Button("Check selected##cat_check", ImVec2(130.0f, 0.0f))) {
        if (const DiscoveredServer* current = selected_server_const())
            check_catalogue_entry(*current);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Offline readiness only. Trades Discovery and the "
                          "live session stay deferred.");
    ImGui::SameLine();
    if (ImGui::Button("Ping selected##cat_ping", ImVec2(125.0f, 0.0f))) {
        if (const DiscoveredServer* current = selected_server_const())
            ping_catalogue_entry(*current);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("One explicit TCP connect. No payload, no handshake; "
                          "result is session-only.");
    ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::Button("Ping local EA##cat_ping_ea", ImVec2(130.0f, 0.0f))) {
        ping_local_ea_ports();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Probe the saved MT5 profiles' feeder/executor ports "
                          "on 127.0.0.1 only.");
    ImGui::SameLine();
    if (ImGui::Button("Save file##cat_save", ImVec2(100.0f, 0.0f)))
        persist_catalogue("Catalogue saved (" +
                           std::to_string(g_catalogue.size()) + " entries)");

    if (!g_cat_probe.empty()) {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", g_cat_probe.c_str());
    }
    if (observer)
        ImGui::TextDisabled("Observer UI: catalogue edits are disabled.");
    ImGui::EndDisabled();

    if (g_cat_delete_requested) {
        g_cat_delete_requested = false;
        ImGui::OpenPopup("Delete catalogue entry");
    }
    ImGui::SetNextWindowSize(ImVec2(390.0f, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Delete catalogue entry", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete catalogue entry '%s'?",
                    g_cat_selected_key.c_str());
        ImGui::TextDisabled("Only this local routing row is removed. "
                            "Saved profiles are not touched.");
        ImGui::Spacing();
        if (ImGui::Button("Delete", ImVec2(110.0f, 30.0f))) {
            catalogue_delete_selected();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f, 30.0f)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void draw_catalogue_table(const std::vector<const DiscoveredServer*>& view,
                          bool observer) {
    section_label("CATALOGUE");
    ImGui::TextDisabled(
        "%zu visible / %zu stored (cap %zu). Latency is session-only.",
        view.size(), g_catalogue.size(),
        static_cast<std::size_t>(kCatalogueMaxEntries));
    const ImGuiTableFlags flags =
        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
        ImGuiTableFlags_SizingFixedFit;
    const float height = ImGui::GetTextLineHeightWithSpacing() * 10.0f;
    if (ImGui::BeginTable("catalogue_table_s1", 9, flags,
                          ImVec2(0.0f, height))) {
        ImGui::TableSetupColumn("state",
                                ImGuiTableColumnFlags_WidthFixed, 140.0f);
        ImGui::TableSetupColumn("kind",
                                ImGuiTableColumnFlags_WidthFixed, 60.0f);
        ImGui::TableSetupColumn("server",
                                ImGuiTableColumnFlags_WidthFixed, 135.0f);
        ImGui::TableSetupColumn("host:port",
                                ImGuiTableColumnFlags_WidthFixed, 180.0f);
        ImGui::TableSetupColumn("source",
                                ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("trade",
                                ImGuiTableColumnFlags_WidthFixed, 65.0f);
        ImGui::TableSetupColumn("latency",
                                ImGuiTableColumnFlags_WidthFixed, 65.0f);
        ImGui::TableSetupColumn("note",
                                ImGuiTableColumnFlags_WidthFixed, 150.0f);
        ImGui::TableSetupColumn("actions",
                                ImGuiTableColumnFlags_WidthFixed, 220.0f);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        for (const DiscoveredServer* entry : view) {
            if (entry == nullptr) continue;
            const std::string key =
                catalogue_key(entry->server, entry->host, entry->port);
            ImGui::PushID(key.c_str());
            ImGui::TableNextRow();

            ImGui::TableSetColumnIndex(0);
            const std::string state = catalogue_status_text(*entry);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(catalogue_status_color(state)),
                "%s", state.c_str());

            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(kind_ui_name(entry->kind));

            ImGui::TableSetColumnIndex(2);
            const bool selected = key == g_cat_selected_key;
            if (ImGui::Selectable(entry->server.c_str(), selected,
                                  ImGuiSelectableFlags_AllowOverlap)) {
                g_cat_selected_key = key;
                fill_cat_form(*entry);
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", key.c_str());

            ImGui::TableSetColumnIndex(3);
            std::string route = entry->host.empty() ? "(label only)" :
                                entry->host;
            if (!entry->host.empty() && entry->port != 0)
                route += ":" + std::to_string(entry->port);
            ImGui::TextUnformatted(route.c_str());

            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(entry->source.empty()
                                       ? "-"
                                       : entry->source.c_str());
            ImGui::TableSetColumnIndex(5);
            if (entry->trade_discovery)
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kPositive), "EXPLICIT");
            else
                ImGui::TextDisabled("-");

            ImGui::TableSetColumnIndex(6);
            if (entry->latency_ms >= 0.0)
                ImGui::Text("%.1f", entry->latency_ms);
            else
                ImGui::TextDisabled("n/a");

            ImGui::TableSetColumnIndex(7);
            ImGui::TextUnformatted(entry->note.empty() ? "-"
                                                       : entry->note.c_str());

            ImGui::TableSetColumnIndex(8);
            ImGui::BeginDisabled(observer);
            if (ImGui::SmallButton("Use")) {
                g_cat_selected_key = key;
                fill_cat_form(*entry);
                use_catalogue_entry(*entry);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Check")) {
                g_cat_selected_key = key;
                fill_cat_form(*entry);
                check_catalogue_entry(*entry);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Ping")) {
                g_cat_selected_key = key;
                fill_cat_form(*entry);
                ping_catalogue_entry(*entry);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Del")) {
                g_cat_selected_key = key;
                fill_cat_form(*entry);
                g_cat_delete_requested = true;
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (view.empty())
        ImGui::TextDisabled("No catalogue rows match the current filters.");
    ImGui::Spacing();
    ImGui::TextWrapped(
        "Trades Discovery is a terminal/broker toggle, not a file fact. The "
        "trade column only mirrors an explicit flag found in the source; the "
        "final check stays deferred until market open.");
    ImGui::Spacing();
    ImGui::TextDisabled(
        "Catalogue file: %s (no credentials, no latency values).",
        g_catalogue_path.c_str());
}

// Batch A2: upsert discovered rows into the catalogue, returning a summary.
std::string upsert_discovered(const std::vector<DiscoveredServer>& rows) {
    std::size_t added = 0;
    std::size_t updated = 0;
    for (const auto& found : rows) {
        bool is_new = false;
        std::string add_error;
        if (!catalogue_upsert(g_catalogue, found, &is_new, &add_error))
            return "stopped: " + add_error;
        if (is_new) ++added;
        else ++updated;
    }
    return std::to_string(rows.size()) + " candidate(s), " +
           std::to_string(added) + " new, " + std::to_string(updated) +
           " updated";
}

// Batch A2: the "Find endpoints" panel. MT5/MT4 reuse scan_server_file; cTrader
// and FIX 4.4 read the Connectors registry; Feed offers local UDP/TCP listener
// scan and replay-directory scan. DPDK is intentionally not enumerable here.
void draw_find_endpoints(bool observer) {
    if (!ImGui::CollapsingHeader("Find endpoints",
                                 ImGuiTreeNodeFlags_DefaultOpen))
        return;
    ImGui::TextDisabled(
        "Discovery only fills catalogue rows; it never writes config or opens "
        "a broker session.");
    const char* sources[] = {"MT5", "MT4", "cTrader", "FIX 4.4", "Feed"};
    ImGui::SetNextItemWidth(200.0f);
    ImGui::Combo("##find_kind", &g_find_kind, sources, IM_ARRAYSIZE(sources));
    ImGui::Separator();

    if (g_find_kind == 0 || g_find_kind == 1) {
        // MT5 / MT4: file-backed server list scan (same parser as before).
        const ConnectionKind kind = g_find_kind == 0 ? ConnectionKind::Mt5
                                                     : ConnectionKind::Mt4;
        ImGui::TextDisabled(g_find_kind == 0
                                ? "MT5: path to servers.dat / servers.ini"
                                : "MT4: path to servers.ini / *.srv");
        ImGui::SetNextItemWidth(-190.0f);
        ImGui::InputTextWithHint("##find_path",
                                 "terminal server export path", g_scan_path,
                                 sizeof(g_scan_path));
        ImGui::SameLine();
        ImGui::BeginDisabled(observer || g_scan_path[0] == '\0');
        if (ImGui::Button("Analyze##find_scan", ImVec2(90.0f, 0.0f))) {
            ServerScan scan;
            std::string error;
            if (!scan_server_file(std::string(g_scan_path), kind, scan,
                                  &error)) {
                g_find_status = "Analyze failed: " + error;
                notice(g_find_status);
            } else {
                g_find_status = "Analyzed " +
                                upsert_discovered(scan.servers) +
                                (scan.truncated ? " (entry cap hit)" : "");
                persist_catalogue(g_find_status);
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Clear##find_clear")) {
            g_scan_path[0] = '\0';
            g_find_status.clear();
        }
    } else if (g_find_kind == 2 || g_find_kind == 3) {
        // cTrader / FIX 4.4: candidate endpoints from the connector registry.
        const bool ctrader = g_find_kind == 2;
        ImGui::TextDisabled(
            ctrader
                ? "cTrader: list cFIX / cTrader FIX endpoints from the "
                  "connector registry (no host is invented)."
                : "FIX 4.4: list generic FIX 4.4 / hftfeed endpoints from the "
                  "connector registry.");
        ImGui::BeginDisabled(observer);
        if (ImGui::Button(ctrader ? "Read cTrader registry"
                                  : "Read FIX 4.4 registry")) {
            RegistryDiscovery disc;
            std::string error;
            const bool ok =
                ctrader ? discover_from_registry(ConnectorFamily::Fix,
                                                 ConnectionKind::CTrader, disc,
                                                 &error)
                        : discover_from_registry(ConnectorFamily::Fix,
                                                 ConnectionKind::Fix44, disc,
                                                 &error);
            if (!ok) {
                (ctrader ? g_find_ct_status : g_find_fix_status) =
                    "registry failed: " + error;
                notice(error);
            } else {
                std::string summary = upsert_discovered(disc.servers);
                (ctrader ? g_find_ct_status : g_find_fix_status) =
                    summary + " (" + disc.note + ")";
                persist_catalogue(summary);
            }
        }
        ImGui::EndDisabled();
    } else {
        // Feed: UDP/DPDK/Replay segmented choice.
        const char* methods[] = {"UDP", "DPDK", "Replay"};
        ImGui::SetNextItemWidth(160.0f);
        ImGui::Combo("##find_feed", &g_find_feed_method, methods,
                     IM_ARRAYSIZE(methods));
        if (g_find_feed_method == 0) {
            ImGui::TextDisabled(
                "UDP: scan local loopback listeners and add each TCP/UDP port "
                "as a Feed row (source-only; no host).");
            ImGui::BeginDisabled(observer);
            if (ImGui::Button("Scan local listeners")) {
                const auto listeners = list_local_listeners();
                std::vector<DiscoveredServer> rows;
                for (const auto& l : listeners) {
                    DiscoveredServer row;
                    row.kind = ConnectionKind::Feed;
                    row.source = "listener";
                    row.server = std::string(l.udp ? "udp:" : "tcp:") +
                                 std::to_string(l.port);
                    row.port = l.port;
                    row.note = l.udp && l.tcp
                                   ? "loopback udp+tcp"
                                   : (l.udp ? "loopback udp" : "loopback tcp");
                    rows.push_back(std::move(row));
                }
                g_find_status = "Listeners: " + upsert_discovered(rows);
                persist_catalogue(g_find_status);
            }
            ImGui::EndDisabled();
        } else if (g_find_feed_method == 1) {
            ImGui::TextDisabled(
                "DPDK: configure dpdk_port / dpdk_eal_args in the engine "
                "config. NIC enumeration needs the DPDK EAL and is not "
                "available from the UI.");
        } else {
            ImGui::TextDisabled("Replay: path to a ticks directory (.tfx/.ticks)");
            ImGui::SetNextItemWidth(-190.0f);
            ImGui::InputTextWithHint("##find_replay", "ticks directory",
                                     &g_find_replay_path);
            ImGui::SameLine();
            ImGui::BeginDisabled(observer || g_find_replay_path.empty());
            if (ImGui::Button("Scan##find_replay_scan", ImVec2(90.0f, 0.0f))) {
                std::vector<ReplayFileInfo> files;
                std::string error;
                if (!scan_replay_dir(g_find_replay_path, files, &error)) {
                    g_find_status = "Replay scan failed: " + error;
                    notice(g_find_status);
                } else {
                    std::vector<DiscoveredServer> rows;
                    std::size_t tick_files = 0;
                    for (const auto& f : files) {
                        if (f.kind != "tfx" && f.kind != "ticks") continue;
                        ++tick_files;
                    }
                    if (tick_files > 0) {
                        DiscoveredServer row;
                        row.kind = ConnectionKind::Feed;
                        row.source = "replay";
                        row.server = "replay:" + g_find_replay_path;
                        row.note = std::to_string(tick_files) +
                                   " tick file(s)";
                        rows.push_back(std::move(row));
                    }
                    g_find_status = "Replay dir: " + std::to_string(files.size()) +
                                    " file(s), " + std::to_string(tick_files) +
                                    " tick file(s)";
                    if (!rows.empty()) {
                        g_find_status += "; " + upsert_discovered(rows);
                        persist_catalogue(g_find_status);
                    }
                }
            }
            ImGui::EndDisabled();
        }
    }
    if (!g_find_status.empty()) ImGui::TextWrapped("%s", g_find_status.c_str());
    if (!g_find_ct_status.empty())
        ImGui::TextDisabled("cTrader: %s", g_find_ct_status.c_str());
    if (!g_find_fix_status.empty())
        ImGui::TextDisabled("FIX 4.4: %s", g_find_fix_status.c_str());
}

void draw_catalogue_tab(bool observer) {
    // Discovery moved back here: one "Find endpoints" panel for every source.
    draw_find_endpoints(observer);
    ImGui::Separator();
    ImGui::TextDisabled(
        "Merged, credential-free inventory. Terminal lists (MT5/MT4) are read "
        "from a file; cTrader/FIX 4.4 come from the registry; Feed from local "
        "listeners or a replay directory.");
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::TextDisabled("FILTER / SORT");
    ImGui::SetNextItemWidth(240.0f);
    ImGui::InputTextWithHint("##cat_filter",
                             "server / host / source / note",
                             &g_cat_filter);
    ImGui::SameLine();
    ImGui::Checkbox("MT5", &g_cat_mt5);
    ImGui::SameLine();
    ImGui::Checkbox("cTrade", &g_cat_ctrade);
    ImGui::SameLine();
    ImGui::Checkbox("FIX 4.4", &g_cat_fix44);
    ImGui::SameLine();
    ImGui::Checkbox("MT4", &g_cat_mt4);
    ImGui::SameLine();
    ImGui::Checkbox("cTrader", &g_cat_ctrader);
    ImGui::SameLine();
    ImGui::Checkbox("Feed", &g_cat_feed);
    ImGui::Checkbox("Trade hint only", &g_cat_trade_only);
    ImGui::SameLine();
    ImGui::Checkbox("Reachable only", &g_cat_reachable_only);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f);
    ImGui::Combo("##cat_sort", &g_cat_sort, "Name\0Latency\0");
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset filter##cat_reset")) {
        g_cat_filter.clear();
        g_cat_mt5 = true;
        g_cat_ctrade = true;
        g_cat_fix44 = true;
        g_cat_mt4 = true;
        g_cat_ctrader = true;
        g_cat_feed = true;
        g_cat_trade_only = false;
        g_cat_reachable_only = false;
        g_cat_sort = 0;
    }

    CatalogueFilter filter;
    filter.text = g_cat_filter;
    filter.mt5 = g_cat_mt5;
    filter.ctrade = g_cat_ctrade;
    filter.fix44 = g_cat_fix44;
    filter.mt4 = g_cat_mt4;
    filter.ctrader = g_cat_ctrader;
    filter.feed = g_cat_feed;
    filter.trade_only = g_cat_trade_only;
    filter.reachable_only = g_cat_reachable_only;
    const auto view = catalogue_view(
        g_catalogue, filter,
        g_cat_sort == 1 ? CatalogueSort::Latency : CatalogueSort::Name);
    draw_catalogue_table(view, observer);

    ImGui::Separator();
    ImGui::Spacing();
    draw_catalogue_form(observer);
}

void conn_port_field(const char* label, const char* id, std::uint16_t& port) {
    ImGui::TextDisabled("%s", label);
    int value = static_cast<int>(port);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.6f +
                            ImGui::GetStyle().FramePadding.x * 2.0f +
                            40.0f);
    if (ImGui::InputInt(id, &value)) {
        value = value < 0 ? 0 : (value > 65535 ? 65535 : value);
        port = static_cast<std::uint16_t>(value);
    }
    ImGui::Spacing();
}

void fill_connector_defaults(const ConnectorDescriptor& desc) {
    g_conn_route = ConnectorRoute{};
    g_conn_route.port = desc.default_port;
    g_conn_route.tls = desc.tls_default;
    g_conn_route.tls_version = "TLS12";
    g_conn_route.password_env = connector_default_password_env(desc.id);
    g_conn_route.api_key_env = connector_default_api_key_env(desc.id);
    g_conn_route.api_secret_env = connector_default_api_secret_env(desc.id);
    g_conn_route.token_env = connector_default_token_env(desc.id);

    if (desc.id == "icmarkets_cfix" || desc.id == "ctrader_fix") {
        g_conn_route.password_env = "CFIXAPI_PASSWORD";
    } else if (desc.id == "hftfeed_fix44") {
        g_conn_route.password_env = "HFTFEED_PASSWORD";
    } else if (desc.id == "generic_fix44") {
        g_conn_route.password_env = "FIXORDER_PASSWORD";
    }
    if (desc.protocol == ConnectorProtocol::Mt5Ea ||
        desc.protocol == ConnectorProtocol::Mt4Ea)
        g_conn_route.token_env = "EA_AUTH_TOKEN";

    if (desc.session == ConnectorSessionKind::Fix44) {
        g_conn_route.heart_bt_int = 30;
        g_conn_route.reset_seq = true;
        if (desc.direction == ConnectorDirection::Orders)
            g_conn_route.sender_sub_id = "ORDER";
        else if (desc.direction == ConnectorDirection::Quotes ||
                 desc.direction == ConnectorDirection::Both)
            g_conn_route.sender_sub_id = "QUOTE";
    } else if (desc.session == ConnectorSessionKind::Itch) {
        g_conn_route.udp = true;
    } else if (desc.session == ConnectorSessionKind::MetaTraderEa) {
        g_conn_route.host = "127.0.0.1";
        g_conn_route.port = 20003;
        g_conn_route.executor_port = 21003;
        g_conn_route.magic_base = 1000000;
    } else if (desc.session == ConnectorSessionKind::CtOpenApi) {
        g_conn_route.tls = true;
        g_conn_route.port = 5035;
        g_conn_route.client_secret_env = "CTRADER_CLIENT_SECRET";
        g_conn_route.access_token_env = "CTRADER_ACCESS_TOKEN";
    }

    g_conn_template_text.clear();
    g_conn_status = connector_validation_text(
        validate_connector_route(desc, g_conn_route));
}

ImU32 connector_maturity_color(ConnectorMaturity maturity) {
    switch (maturity) {
        case ConnectorMaturity::Native: return kPositive;
        case ConnectorMaturity::Template: return kInfo;
        case ConnectorMaturity::Catalogued: return kMutedFg;
        case ConnectorMaturity::Deferred: return kNegative;
    }
    return kMutedFg;
}

void draw_connector_table(
    const std::vector<const ConnectorDescriptor*>& view) {
    section_label("CONNECTOR CATALOGUE");
    ImGui::TextDisabled(
        "%zu visible / %zu documented or native. Native rows are adapters "
        "shipped here; template rows render offline routing text only.",
        view.size(), connector_catalogue().size());
    const ImGuiTableFlags flags =
        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
        ImGuiTableFlags_SizingFixedFit;
    const float height = ImGui::GetTextLineHeightWithSpacing() * 10.0f;
    if (ImGui::BeginTable("connector_table_s25", 7, flags,
                          ImVec2(0.0f, height))) {
        ImGui::TableSetupColumn("venue",
                                ImGuiTableColumnFlags_WidthFixed, 180.0f);
        ImGui::TableSetupColumn("id",
                                ImGuiTableColumnFlags_WidthFixed, 130.0f);
        ImGui::TableSetupColumn("protocol",
                                ImGuiTableColumnFlags_WidthFixed, 140.0f);
        ImGui::TableSetupColumn("flow",
                                ImGuiTableColumnFlags_WidthFixed, 95.0f);
        ImGui::TableSetupColumn("maturity",
                                ImGuiTableColumnFlags_WidthFixed, 90.0f);
        ImGui::TableSetupColumn("template",
                                ImGuiTableColumnFlags_WidthFixed, 110.0f);
        ImGui::TableSetupColumn("wp7 doc",
                                ImGuiTableColumnFlags_WidthFixed, 165.0f);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        for (const ConnectorDescriptor* desc : view) {
            if (desc == nullptr) continue;
            ImGui::PushID(desc->id.c_str());
            ImGui::TableNextRow();

            ImGui::TableSetColumnIndex(0);
            const bool selected = desc->id == g_conn_selected_id;
            if (ImGui::Selectable(desc->display.c_str(), selected,
                                  ImGuiSelectableFlags_AllowOverlap)) {
                g_conn_selected_id = desc->id;
                fill_connector_defaults(*desc);
            }

            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(desc->id.c_str());

            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(
                connector_protocol_name(desc->protocol));

            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(
                connector_direction_name(desc->direction));

            ImGui::TableSetColumnIndex(4);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(
                    connector_maturity_color(desc->maturity)),
                "%s", connector_maturity_name(desc->maturity));

            ImGui::TableSetColumnIndex(5);
            ImGui::TextUnformatted(
                connector_session_kind_name(desc->session));

            ImGui::TableSetColumnIndex(6);
            ImGui::TextUnformatted(desc->source_doc.empty()
                                       ? "-"
                                       : desc->source_doc.c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (view.empty())
        ImGui::TextDisabled("No connectors match the current filters.");
}

void draw_connector_status() {
    ImU32 color = kInfo;
    if (g_conn_status.rfind("READY", 0) == 0) color = kPositive;
    else if (g_conn_status.rfind("BLOCKED", 0) == 0) color = kNegative;
    ImGui::PushStyleColor(ImGuiCol_Text,
                          ImGui::ColorConvertU32ToFloat4(color));
    ImGui::TextWrapped("%s", g_conn_status.c_str());
    ImGui::PopStyleColor();
}

void draw_connector_detail(const ConnectorDescriptor& desc, bool observer) {
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kForeground), "%s",
                       desc.display.c_str());
    ImGui::SameLine();
    ImGui::TextColored(
        ImGui::ColorConvertU32ToFloat4(connector_maturity_color(desc.maturity)),
        "%s", connector_maturity_name(desc.maturity));
    ImGui::TextDisabled(
        "id %s | %s | %s | %s", desc.id.c_str(),
        connector_protocol_name(desc.protocol),
        connector_family_name(desc.family),
        connector_direction_name(desc.direction));
    if (!desc.provider_connector.empty())
        ImGui::TextDisabled("native provider connector: %s",
                           desc.provider_connector.c_str());
    ImGui::TextDisabled(
        "WP7 source: %s",
        desc.source_doc.empty() ? "native / repository" : desc.source_doc.c_str());
    ImGui::TextWrapped("%s", desc.notes.c_str());

    if (desc.session == ConnectorSessionKind::None) {
        ImGui::Spacing();
        ImGui::TextDisabled(
            "No generated session template for this row. It is listed so the "
            "catalogue is complete; it does not claim an adapter, connectivity "
            "or venue certification.");
        return;
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    section_label("OFFLINE SESSION TEMPLATE");
    ImGui::TextDisabled(
        "Fill routing values only. Credential fields below accept environment-"
        "variable NAMES; this tab never asks for a password, key or token value.");
    ImGui::Spacing();

    ImGui::BeginDisabled(observer);
    const bool ea = desc.session == ConnectorSessionKind::MetaTraderEa;
    input_text_field(ea ? "Bind host" : "Host", "##s25_host",
                     g_conn_route.host);
    conn_port_field(ea ? "Feeder port" : "Port", "##s25_port",
                    g_conn_route.port);

    if (desc.session == ConnectorSessionKind::Fix44) {
        ImGui::Checkbox("TLS (implicit)", &g_conn_route.tls);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(120.0f);
        ImGui::InputTextWithHint("##s25_tlsver", "TLS12",
                                 &g_conn_route.tls_version);
        input_text_field("SenderCompID", "##s25_sender",
                         g_conn_route.sender_comp_id);
        input_text_field("TargetCompID", "##s25_target",
                         g_conn_route.target_comp_id);
        input_text_field("SenderSubID (optional)", "##s25_sendersub",
                         g_conn_route.sender_sub_id);
        input_text_field("TargetSubID (optional)", "##s25_targetsub",
                         g_conn_route.target_sub_id);
        input_text_field("Username / tag 553", "##s25_username",
                         g_conn_route.username);
        input_text_field("Account (optional)", "##s25_account",
                         g_conn_route.account);
        input_text_field("Password environment name", "##s25_pwenv",
                         g_conn_route.password_env);
        int heart = g_conn_route.heart_bt_int;
        ImGui::TextDisabled("HeartBtInt (5..60 s)");
        ImGui::SetNextItemWidth(120.0f);
        if (ImGui::InputInt("##s25_heart", &heart)) {
            heart = heart < 5 ? 5 : (heart > 60 ? 60 : heart);
            g_conn_route.heart_bt_int = heart;
        }
        ImGui::Checkbox("Reset sequence numbers", &g_conn_route.reset_seq);
        ImGui::Checkbox("cFIX volume in units",
                        &g_conn_route.volume_in_units);
        ImGui::SameLine();
        ImGui::Checkbox("cFIX omit 59",
                        &g_conn_route.omit_time_in_force);
        ImGui::SameLine();
        ImGui::Checkbox("cFIX omit 21",
                        &g_conn_route.omit_handl_inst);
        ImGui::SameLine();
        ImGui::Checkbox("cFIX MDUpdateType",
                        &g_conn_route.md_update_type_incremental);
    } else if (desc.session == ConnectorSessionKind::CryptoApi) {
        ImGui::TextDisabled("Transport: TLS 1.2 (locked for API sessions)");
        input_text_field("API key environment name", "##s25_keyenv",
                         g_conn_route.api_key_env);
        input_text_field("API secret environment name", "##s25_secretenv",
                         g_conn_route.api_secret_env);
        input_text_field("REST path", "##s25_restpath",
                         g_conn_route.rest_path);
        input_text_field("WebSocket path", "##s25_wspath",
                         g_conn_route.ws_path);
    } else if (desc.session == ConnectorSessionKind::Itch) {
        ImGui::Checkbox("UDP transport (off = TCP)", &g_conn_route.udp);
        input_text_field("Login", "##s25_itchlogin", g_conn_route.username);
        input_text_field("Password environment name", "##s25_itchpwenv",
                         g_conn_route.password_env);
        input_text_field("Multicast group (optional)",
                         "##s25_multicast", g_conn_route.multicast_group);
        input_text_field("Interface (optional)", "##s25_interface",
                         g_conn_route.interface_name);
    } else if (desc.session == ConnectorSessionKind::MetaTraderEa) {
        ImGui::TextDisabled("Transport: plain TCP, loopback only (locked)");
        conn_port_field("Executor port", "##s25_execport",
                        g_conn_route.executor_port);
        input_text_field("EA token environment name", "##s25_tokenenv",
                         g_conn_route.token_env);
        int magic = static_cast<int>(g_conn_route.magic_base);
        ImGui::TextDisabled("Magic base (0 = EA default)");
        ImGui::SetNextItemWidth(180.0f);
        if (ImGui::InputInt("##s25_magic", &magic)) {
            magic = magic < 0 ? 0 : magic;
            g_conn_route.magic_base = static_cast<std::uint32_t>(magic);
        }
    } else if (desc.session == ConnectorSessionKind::CtOpenApi) {
        ImGui::TextDisabled("Transport: TLS 1.2 (locked by Open API)");
        input_text_field("Client secret environment name", "##s25_clientenv",
                         g_conn_route.client_secret_env);
        input_text_field("Access token environment name", "##s25_tokenenvct",
                         g_conn_route.access_token_env);
        input_text_field("Account id (ctidTraderAccountId)", "##s25_acct",
                         g_conn_route.account);
        input_text_field("Password environment name (optional)",
                         "##s25_pwenvct", g_conn_route.password_env);
    }

    input_text_field(
        desc.session == ConnectorSessionKind::CtOpenApi
            ? "Symbol map SYMBOL=NUMERIC_ID,..."
            : "Symbol map FROM=TO,...",
        "##s25_symbolmap", g_conn_route.symbol_map);
    input_text_field("Symbol suffix (optional)", "##s25_suffix",
                     g_conn_route.symbol_suffix);

    ImGui::Spacing();
    if (ImGui::Button("Validate route##s25_validate", ImVec2(150.0f, 0.0f))) {
        g_conn_status = connector_validation_text(
            validate_connector_route(desc, g_conn_route));
    }
    ImGui::SameLine();
    if (ImGui::Button("Render template##s25_render", ImVec2(170.0f, 0.0f))) {
        const ConnectorValidation validation =
            validate_connector_route(desc, g_conn_route);
        std::string rendered;
        std::string error;
        if (render_connector_template(desc, g_conn_route, rendered, &error)) {
            g_conn_template_text = std::move(rendered);
            g_conn_status = connector_validation_text(validation);
        } else {
            g_conn_template_text.clear();
            g_conn_status = "BLOCKED | " + error;
        }
    }
    ImGui::EndDisabled();

    ImGui::Spacing();
    draw_connector_status();
    if (!observer)
        ImGui::TextDisabled(
            "READY means the offline text is complete, not that the venue "
            "accepted a logon or Trades Discovery.");
    ImGui::Spacing();
    if (!g_conn_template_text.empty()) {
        ImGui::InputTextMultiline("##s25_template", &g_conn_template_text,
                                  ImVec2(-1.0f,
                                         ImGui::GetTextLineHeight() * 14.0f),
                                  ImGuiInputTextFlags_ReadOnly);
        if (ImGui::Button("Copy template##s25_copy", ImVec2(150.0f, 0.0f))) {
            ImGui::SetClipboardText(g_conn_template_text.c_str());
            g_conn_status = "Template copied. No profile or credential was "
                            "stored by this action.";
        }
        ImGui::SameLine();
        ImGui::TextDisabled("Clipboard only; nothing is persisted.");
    }
}

// Batch B1: compact, read-only registry panel shown inside each connector
// sub-tab. It reuses connector_catalogue() and connector_view(); no new data.
void draw_connector_registry_panel(ConnectorFamily family,
                                   ConnectorProtocol protocol_filter,
                                   ConnectorProtocol protocol_filter2,
                                   bool use_protocol_filter,
                                   const char* table_id, bool observer) {
    // Unique header id per panel: cTrade draws two (Open API + FIX), and a
    // repeated "Connector registry (read-only)" label collides in ImGui.
    const std::string header = std::string("Connector registry (read-only)###") +
                               (table_id != nullptr ? table_id : "reg");
    if (!ImGui::CollapsingHeader(header.c_str())) return;
    std::vector<const ConnectorDescriptor*> rows;
    for (const auto& desc : connector_catalogue()) {
        if (desc.family != family) continue;
        if (use_protocol_filter && desc.protocol != protocol_filter &&
            desc.protocol != protocol_filter2)
            continue;
        if (desc.maturity == ConnectorMaturity::Deferred) continue;
        rows.push_back(&desc);
    }
    std::sort(rows.begin(), rows.end(),
              [](const ConnectorDescriptor* a, const ConnectorDescriptor* b) {
                  return a->display < b->display;
              });
    if (rows.empty()) {
        ImGui::TextDisabled("No registry rows for this family.");
        return;
    }
    const ImGuiTableFlags flags = ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingFixedFit |
                                  ImGuiTableFlags_ScrollY;
    const float height = ImGui::GetTextLineHeightWithSpacing() * 6.0f;
    if (ImGui::BeginTable(table_id, 5, flags, ImVec2(0.0f, height))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        for (const char* c :
             {"venue", "id", "protocol", "maturity", "template"})
            ImGui::TableSetupColumn(c);
        ImGui::TableHeadersRow();
        for (const ConnectorDescriptor* desc : rows) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(desc->display.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextDisabled("%s", desc->id.c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(connector_protocol_name(desc->protocol));
            ImGui::TableSetColumnIndex(3);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(
                    connector_maturity_color(desc->maturity)),
                "%s", connector_maturity_name(desc->maturity));
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(
                desc->session != ConnectorSessionKind::None ? "ships"
                                                            : "none");
        }
        ImGui::EndTable();
    }
    ImGui::TextDisabled(
        "Offline templates only; registry rows never open a socket or store a "
        "credential.");
    (void)observer;
}

[[maybe_unused]] void draw_connectors_tab(bool observer) {
    section_label("CONNECTOR SDK (S25) - OFFLINE CATALOGUE");
    ImGui::TextDisabled(
        "Every WP7 connector page plus the native adapters. A template fixes "
        "routing and symbol naming only; this tab opens no socket and stores "
        "no credential.");
    ImGui::TextDisabled(
        "Credential fields accept environment-variable NAMES only. Live logon, "
        "quote certification and Trades Discovery stay deferred until market "
        "open with the real accounts.");
    ImGui::Spacing();

    if (g_conn_selected_id.empty()) {
        if (const ConnectorDescriptor* first =
                hft::find_connector("ctrader_fix")) {
            g_conn_selected_id = first->id;
            fill_connector_defaults(*first);
        }
    }

    ImGui::TextDisabled("FILTER / SORT");
    ImGui::SetNextItemWidth(280.0f);
    ImGui::InputTextWithHint("##s25_filter",
                             "venue / id / protocol / note",
                             &g_conn_filter);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    ImGui::Combo("##s25_sort", &g_conn_sort,
                 "Name\0Maturity\0Protocol\0");

    ImGui::Checkbox("FIX##s25_fix", &g_conn_fix);
    ImGui::SameLine();
    ImGui::Checkbox("cTrader##s25_ct", &g_conn_ct);
    ImGui::SameLine();
    ImGui::Checkbox("API##s25_api", &g_conn_api);
    ImGui::SameLine();
    ImGui::Checkbox("ITCH##s25_itch", &g_conn_itch);
    ImGui::SameLine();
    ImGui::Checkbox("EA##s25_ea", &g_conn_ea);
    ImGui::SameLine();
    ImGui::Checkbox("Server##s25_server", &g_conn_server);
    ImGui::SameLine();
    ImGui::Checkbox("Feed##s25_feed", &g_conn_feed);
    ImGui::SameLine();
    ImGui::Checkbox("Replay##s25_replay", &g_conn_replay);
    ImGui::SameLine();
    ImGui::Checkbox("Remote##s25_remote", &g_conn_remote);
    ImGui::SameLine();
    ImGui::Checkbox("Universal##s25_universal", &g_conn_universal);

    ImGui::TextDisabled("MATURITY");
    ImGui::Checkbox("Native##s25_mnative", &g_conn_native);
    ImGui::SameLine();
    ImGui::Checkbox("Template##s25_mtemplate", &g_conn_template);
    ImGui::SameLine();
    ImGui::Checkbox("Catalogued##s25_mcat", &g_conn_catalogued);
    ImGui::SameLine();
    ImGui::Checkbox("Deferred##s25_mdefer", &g_conn_deferred);
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset filters##s25_reset")) {
        g_conn_filter.clear();
        g_conn_fix = true;
        g_conn_ct = true;
        g_conn_api = true;
        g_conn_itch = true;
        g_conn_ea = true;
        g_conn_server = true;
        g_conn_feed = true;
        g_conn_replay = true;
        g_conn_remote = true;
        g_conn_universal = true;
        g_conn_native = true;
        g_conn_template = true;
        g_conn_catalogued = true;
        g_conn_deferred = false;
        g_conn_sort = 0;
    }

    ConnectorFilter filter;
    filter.text = g_conn_filter;
    filter.fix = g_conn_fix;
    filter.ct_trader = g_conn_ct;
    filter.api = g_conn_api;
    filter.itch = g_conn_itch;
    filter.ea = g_conn_ea;
    filter.server = g_conn_server;
    filter.native_feed = g_conn_feed;
    filter.replay = g_conn_replay;
    filter.remote = g_conn_remote;
    filter.universal = g_conn_universal;
    filter.native = g_conn_native;
    filter.template_ready = g_conn_template;
    filter.catalogued = g_conn_catalogued;
    filter.deferred = g_conn_deferred;

    const ConnectorSort sort =
        g_conn_sort == 1 ? ConnectorSort::Maturity
                         : (g_conn_sort == 2 ? ConnectorSort::Protocol
                                             : ConnectorSort::Name);
    const auto view = connector_view(filter, sort);
    draw_connector_table(view);
    ImGui::Separator();
    ImGui::Spacing();

    const ConnectorDescriptor* selected =
        hft::find_connector(g_conn_selected_id);
    if (selected != nullptr)
        draw_connector_detail(*selected, observer);
    else
        ImGui::TextDisabled("Select a connector row to inspect its template.");
}

void profiles_changed() {
    if (g_engine_active) g_restart_required = true;
}

void save_mt5(ConnectionsPrefs& prefs) {
    g_mt5_edit.p.name = trim_copy(g_mt5_edit.p.name);
    std::string error;
    if (!g_store.save_mt5(g_mt5_edit.p, &error)) {
        notice("MT5 save failed: " + error);
        return;
    }
    const std::string saved = g_mt5_edit.p.name;
    reload_lists(prefs);
    select_mt5(saved);
    profiles_changed();
    notice("MT5 profile saved: " + saved);
}

void save_mt4(ConnectionsPrefs& prefs) {
    g_mt4_edit.p.name = trim_copy(g_mt4_edit.p.name);
    std::string error;
    if (!g_store.save_mt4(g_mt4_edit.p, &error)) {
        notice("MT4 save failed: " + error);
        return;
    }
    const std::string saved = g_mt4_edit.p.name;
    reload_lists(prefs);
    select_mt4(saved);
    profiles_changed();
    notice("MT4 profile saved: " + saved);
}

void save_ctrade(ConnectionsPrefs& prefs) {
    g_ctrade_edit.p.name = trim_copy(g_ctrade_edit.p.name);
    g_ctrade_edit.p.host = trim_copy(g_ctrade_edit.p.host);
    g_ctrade_edit.p.sender_sub_id =
        trim_copy(g_ctrade_edit.p.sender_sub_id);
    if (g_ctrade_edit.p.sender_sub_id.empty())
        g_ctrade_edit.p.sender_sub_id = "QUOTE";
    std::string error;
    if (!g_store.save_ctrade(g_ctrade_edit.p, &error)) {
        notice("cTrade save failed: " + error);
        return;
    }
    const std::string saved = g_ctrade_edit.p.name;
    reload_lists(prefs);
    select_ctrade(saved);
    profiles_changed();
    notice("cTrade profile saved: " + saved);
}

void draw_mt5_editor(ConnectionsPrefs& prefs, bool observer) {
    Mt5Profile& p = g_mt5_edit.p;
    ImGui::BeginDisabled(observer);
    section_label("MT5 ACCOUNT");
    ImGui::SameLine();
    if (ImGui::Button("+##mt5_new", ImVec2(28.0f, 26.0f))) new_mt5();
    ImGui::SameLine();
    ImGui::TextDisabled("new profile");
    ImGui::Spacing();
    input_text_field("Profile name", "##mt5_name", p.name);
    input_port_field("Feeder port - MqlPriceFeeder",
                     "##mt5_feeder", p.feeder_port);
    input_port_field("Executor port - MqlTradeExecutor",
                     "##mt5_executor", p.executor_port);

    ImGui::SeparatorText("Terminal reference");
    ImGui::TextDisabled("The EA bridge uses the two ports only.");
    input_text_field("Login (MT5 account)", "##mt5_login", p.login);
    field_label("Password (terminal login)");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText("##mt5_password", &p.password,
                     ImGuiInputTextFlags_Password);
    if (p.password.empty())
        text_colored(kWarn, "empty - not stored on this PC");
    else
        text_colored(kPositive, "stored (DPAPI, masked)");
    if (!p.password.empty()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear##mt5_pw")) p.password.clear();
    }
    ImGui::Spacing();
    input_text_field("Server", "##mt5_server", p.server);

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Button,
                          ImGui::ColorConvertU32ToFloat4(kAccent));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          ImGui::ColorConvertU32ToFloat4(kAccent));
    ImGui::PushStyleColor(ImGuiCol_Text,
                          ImGui::ColorConvertU32ToFloat4(kBackground));
    if (ImGui::Button(g_mt5_edit.is_new ? "Save new profile##mt5_save"
                                        : "Save changes##mt5_save",
                      ImVec2(180.0f, 30.0f)))
        save_mt5(prefs);
    ImGui::PopStyleColor(3);
    ImGui::SameLine();
    ImGui::BeginDisabled(g_mt5_edit.is_new);
    if (ImGui::Button("Delete##mt5_delete", ImVec2(100.0f, 30.0f)))
        ImGui::OpenPopup("Delete MT5 profile");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Test ports##mt5_test", ImVec2(110.0f, 30.0f))) {
        const bool feed = tcp_v4_listener(p.feeder_port);
        const bool exec = tcp_v4_listener(p.executor_port);
        g_mt5_probe_state = feed && exec ? 1 : (feed || exec ? 2 : 3);
        char probe[160];
        std::snprintf(probe, sizeof(probe),
                      "feeder %u %s  |  executor %u %s",
                      static_cast<unsigned>(p.feeder_port),
                      feed ? "LISTENING" : "closed",
                      static_cast<unsigned>(p.executor_port),
                      exec ? "LISTENING" : "closed");
        g_mt5_probe_text = probe;
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    if (g_mt5_probe_state != 0) {
        text_colored(g_mt5_probe_state == 1
                         ? kPositive
                         : (g_mt5_probe_state == 2 ? kWarn : kNegative),
                     g_mt5_probe_text);
        if (g_mt5_probe_state == 1)
            ImGui::TextDisabled(
                "Listener only - open AUDIT to confirm this EA is attached.");
    }
    if (!g_mt5_edit.is_new) {
        text_colored(kMutedFg, "Editing: " + g_mt5_edit.original);
        if (mt5_dirty()) {
            ImGui::SameLine();
            text_colored(kWarn, "UNSAVED");
        }
    } else {
        text_colored(kWarn, "NEW - not saved yet");
    }
    if (observer)
        ImGui::TextDisabled("Observer UI: editing is disabled.");

    ImGui::SetNextWindowSize(ImVec2(390.0f, 0.0f),
                             ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Delete MT5 profile", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete saved profile '%s'?",
                    g_mt5_edit.original.c_str());
        ImGui::TextDisabled("The MT5 terminal login itself is not touched.");
        ImGui::Spacing();
        if (ImGui::Button("Delete", ImVec2(110.0f, 30.0f))) {
            std::string error;
            if (g_store.delete_mt5(g_mt5_edit.original, &error)) {
                const std::string gone = g_mt5_edit.original;
                reload_lists(prefs);
                if (!g_mt5.empty()) select_mt5(g_mt5.front().name);
                else new_mt5();
                profiles_changed();
                notice("MT5 profile deleted: " + gone);
            } else {
                notice("MT5 delete failed: " + error);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f, 30.0f)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void draw_mt4_editor(ConnectionsPrefs& prefs, bool observer) {
    Mt4Profile& p = g_mt4_edit.p;
    ImGui::BeginDisabled(observer);
    section_label("MT4 ACCOUNT");
    ImGui::SameLine();
    if (ImGui::Button("+##mt4_new", ImVec2(28.0f, 26.0f))) new_mt4();
    ImGui::SameLine();
    ImGui::TextDisabled("new profile");
    ImGui::Spacing();
    input_text_field("Profile name", "##mt4_name", p.name);
    input_port_field("Feeder port - MqlPriceFeeder", "##mt4_feeder",
                     p.feeder_port);
    input_port_field("Executor port - MqlTradeExecutor", "##mt4_executor",
                     p.executor_port);

    ImGui::SeparatorText("Terminal reference");
    ImGui::TextDisabled("The EA bridge uses the two ports only.");
    input_text_field("Login (MT4 account)", "##mt4_login", p.login);
    field_label("Password (terminal login)");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText("##mt4_password", &p.password,
                     ImGuiInputTextFlags_Password);
    if (p.password.empty())
        text_colored(kWarn, "empty - not stored on this PC");
    else
        text_colored(kPositive, "stored (DPAPI, masked)");
    if (!p.password.empty()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear##mt4_pw")) p.password.clear();
    }
    ImGui::Spacing();
    input_text_field("Server", "##mt4_server", p.server);

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Button,
                          ImGui::ColorConvertU32ToFloat4(kAccent));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          ImGui::ColorConvertU32ToFloat4(kAccent));
    ImGui::PushStyleColor(ImGuiCol_Text,
                          ImGui::ColorConvertU32ToFloat4(kBackground));
    if (ImGui::Button(g_mt4_edit.is_new ? "Save new profile##mt4_save"
                                        : "Save changes##mt4_save",
                      ImVec2(180.0f, 30.0f)))
        save_mt4(prefs);
    ImGui::PopStyleColor(3);
    ImGui::SameLine();
    ImGui::BeginDisabled(g_mt4_edit.is_new);
    if (ImGui::Button("Delete##mt4_delete", ImVec2(100.0f, 30.0f)))
        ImGui::OpenPopup("Delete MT4 profile");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Test ports##mt4_test", ImVec2(110.0f, 30.0f))) {
        const bool feed = tcp_v4_listener(p.feeder_port);
        const bool exec = tcp_v4_listener(p.executor_port);
        char probe[160];
        std::snprintf(probe, sizeof(probe),
                      "feeder %u %s  |  executor %u %s",
                      static_cast<unsigned>(p.feeder_port),
                      feed ? "LISTENING" : "closed",
                      static_cast<unsigned>(p.executor_port),
                      exec ? "LISTENING" : "closed");
        g_mt4_probe_state = feed && exec ? 1 : (feed || exec ? 2 : 3);
        g_mt4_probe_text = probe;
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    if (!g_mt4_probe_text.empty())
        text_colored(g_mt4_probe_state == 1
                         ? kPositive
                         : (g_mt4_probe_state == 2 ? kWarn : kNegative),
                     g_mt4_probe_text);
    if (!g_mt4_edit.is_new) {
        text_colored(kMutedFg, "Editing: " + g_mt4_edit.original);
        if (mt4_dirty()) {
            ImGui::SameLine();
            text_colored(kWarn, "UNSAVED");
        }
    } else {
        text_colored(kWarn, "NEW - not saved yet");
    }
    if (observer)
        ImGui::TextDisabled("Observer UI: editing is disabled.");

    ImGui::SetNextWindowSize(ImVec2(390.0f, 0.0f),
                             ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Delete MT4 profile", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete saved profile '%s'?",
                    g_mt4_edit.original.c_str());
        ImGui::TextDisabled("The MT4 terminal login itself is not touched.");
        ImGui::Spacing();
        if (ImGui::Button("Delete", ImVec2(110.0f, 30.0f))) {
            std::string error;
            if (g_store.delete_mt4(g_mt4_edit.original, &error)) {
                const std::string gone = g_mt4_edit.original;
                reload_lists(prefs);
                if (!g_mt4.empty()) select_mt4(g_mt4.front().name);
                else new_mt4();
                profiles_changed();
                notice("MT4 profile deleted: " + gone);
            } else {
                notice("MT4 delete failed: " + error);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f, 30.0f)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

std::string cfix_sym_ini_path() {
    return (std::filesystem::path(state_dir()) / "cfix_symbols.ini").string();
}

// Load the symbol set from the selected config into the editor rows. Keeps the
// index-aligned symbols[i] <-> cfix_symbol[i] pairing; per-symbol economics are
// read from "<SYM>.point/contract_size/max_spread_points".
void cfix_sym_load(const std::string& cfg_path) {
    g_cfix_sym_rows.clear();
    g_cfix_sym_status.clear();
    bool loaded = false;
    const AppConfig cfg = load_app_config(cfg_path, &loaded);
    if (!loaded) {
        g_cfix_sym_status = "config not loaded: " + cfg_path;
        return;
    }
    const std::vector<std::string> names = split_list(cfg.symbols);
    const std::vector<std::string> ids = split_list(cfg.cfix_symbol);
    for (std::size_t i = 0; i < names.size(); ++i) {
        CfixSymRow r;
        r.name = names[i];
        r.security_id = i < ids.size() ? ids[i] : std::string();
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.10g",
                      lookup_num(cfg.raw, names[i] + ".point", cfg.point));
        r.point = buf;
        std::snprintf(buf, sizeof(buf), "%.10g",
                      lookup_num(cfg.raw, names[i] + ".contract_size",
                                 100000.0));
        r.contract_size = buf;
        const double ms = lookup_num(cfg.raw, names[i] + ".max_spread_points",
                                     0.0);
        std::snprintf(buf, sizeof(buf), "%.10g", ms);
        r.max_spread_points = buf;
        g_cfix_sym_rows.push_back(std::move(r));
    }
    g_cfix_sym_src = cfg_path;
    g_cfix_sym_status =
        "loaded " + std::to_string(names.size()) + " symbol(s) from config";
    if (names.size() != ids.size())
        g_cfix_sym_status += " — WARNING symbols/cfix_symbol count differ";
}

// Write the editor rows to state/cfix_symbols.ini (rendered by the shared
// parser's renderer so UI and engine agree on the format).
std::string cfix_sym_save() {
    std::vector<hft::CfixSymbolRow> rows;
    for (const auto& r : g_cfix_sym_rows) {
        if (r.name.empty() && r.security_id.empty()) continue;
        hft::CfixSymbolRow o;
        o.name = r.name;
        o.security_id = r.security_id;
        char* end = nullptr;
        o.point = std::strtod(r.point.c_str(), &end);
        o.contract_size = std::strtod(r.contract_size.c_str(), nullptr);
        o.max_spread_points = std::strtod(r.max_spread_points.c_str(), nullptr);
        rows.push_back(std::move(o));
    }
    std::string err;
    // Validate by re-parsing the rendered text (one source of truth).
    const std::string text = hft::render_cfix_symbols(rows);
    std::vector<hft::CfixSymbolRow> check;
    if (!hft::parse_cfix_symbols(text, check, &err))
        return "invalid: " + err;
    std::ofstream out(cfix_sym_ini_path(), std::ios::trunc);
    if (!out) return "cannot write " + cfix_sym_ini_path();
    out << text;
    return "saved " + std::to_string(check.size()) + " symbol(s) to " +
           cfix_sym_ini_path();
}

// Export an "effective" config: apply the current cFIX symbol rows (symbols /
// cfix_symbol + <SYM>.* economics) onto the base config and write ONE valid
// flat JSON to config/derived/. Never overwrites (fresh name if taken) and
// never modifies the repo config. Validates before writing.
std::string cfix_export_effective(const std::string& cfg_path) {
    bool loaded = false;
    const AppConfig cfg = load_app_config(cfg_path, &loaded);
    if (!loaded) return "config not loaded: " + cfg_path;

    std::map<std::string, std::string> ov;
    std::string names, ids;
    for (const auto& r : g_cfix_sym_rows) {
        if (r.name.empty()) continue;
        if (!names.empty()) { names += ','; ids += ','; }
        names += r.name;
        ids += r.security_id;
        ov[r.name + ".point"] = r.point.empty() ? "0" : r.point;
        if (!r.contract_size.empty())
            ov[r.name + ".contract_size"] = r.contract_size;
        if (!r.max_spread_points.empty() && r.max_spread_points != "0")
            ov[r.name + ".max_spread_points"] = r.max_spread_points;
    }
    if (!names.empty()) ov["symbols"] = names;
    if (!ids.empty()) ov["cfix_symbol"] = ids;

    const std::string merged = hft::merge_config_json(cfg.raw, ov);
    // Validate the merged document before writing.
    for (const auto& v : hft::validate_cfg_scalars(merged))
        return "invalid export: " + v.key + " " + v.message;

    std::error_code ec;
    std::filesystem::create_directories("config/derived", ec);
    std::string stem = std::filesystem::path(cfg_path).stem().string();
    std::filesystem::path out =
        std::filesystem::path("config/derived") / (stem + "_effective.json");
    int n = 1;
    while (std::filesystem::exists(out, ec)) {
        out = std::filesystem::path("config/derived") /
              (stem + "_effective_" + std::to_string(n++) + ".json");
    }
    std::ofstream f(out, std::ios::trunc);
    if (!f) return "cannot write " + out.string();
    f << merged; // pure JSON (valid --config); source config unchanged
    return "exported " + out.generic_string();
}

void draw_ctrade_symbols_editor(ConnectionsPrefs& prefs, bool observer) {
    if (!ImGui::CollapsingHeader("cFIX symbols (runtime override)")) return;
    const std::string cfg = resolve_config(
        prefs.strategy == 0 ? prefs.engine_cfg_one : prefs.engine_cfg_two);
    ImGui::TextDisabled(
        "Edits symbols/SecurityIDs + economics for the NEXT START only; the "
        "repo config is never modified (writes state/cfix_symbols.ini).");
    ImGui::BeginDisabled(observer);
    if (ImGui::Button("Load from config##cfs_load")) cfix_sym_load(cfg);
    ImGui::SameLine();
    if (ImGui::Button("Add row##cfs_add"))
        g_cfix_sym_rows.push_back(CfixSymRow{});
    ImGui::SameLine();
    // Poin 3: pull the broker's real id|name map (written by the engine after
    // the cFIX Security List 35=y). Merge symbols not already present; point/
    // contract are left for the operator (they are per-instrument facts).
    if (ImGui::Button("Import from Security List##cfs_import")) {
        std::ifstream in("state/cfix_security_list.txt", std::ios::binary);
        int added = 0;
        if (!in) {
            g_cfix_sym_status = "no state/cfix_security_list.txt — run a cFIX "
                                "discovery START first";
        } else {
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty() || line[0] == '#') continue;
                const std::size_t bar = line.find('|');
                if (bar == std::string::npos) continue;
                CfixSymRow r;
                r.security_id = line.substr(0, bar);
                r.name = line.substr(bar + 1);
                bool exists = false;
                for (const auto& e : g_cfix_sym_rows)
                    if (e.name == r.name) { exists = true; break; }
                if (!exists) {
                    g_cfix_sym_rows.push_back(std::move(r));
                    ++added;
                }
            }
            g_cfix_sym_status =
                "imported " + std::to_string(added) +
                " symbol(s) from Security List; set point/contract then Save";
        }
        notice(g_cfix_sym_status);
    }
    ImGui::SameLine();
    // Poin 3b: fill each row's point from the broker SPEC the engine persisted
    // (state/broker_spec.txt "symbol|point|digits|min|max|step"). Matches by
    // row name; leaves contract_size for the operator.
    if (ImGui::Button("Fill point from SPEC##cfs_spec")) {
        std::ifstream in("state/broker_spec.txt", std::ios::binary);
        if (!in) {
            g_cfix_sym_status = "no state/broker_spec.txt — run a START with the "
                                "EA attached first";
        } else {
            std::map<std::string, std::string> point_by_sym;
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                const std::size_t b1 = line.find('|');
                if (b1 == std::string::npos) continue;
                const std::size_t b2 = line.find('|', b1 + 1);
                if (b2 == std::string::npos) continue;
                point_by_sym[line.substr(0, b1)] =
                    line.substr(b1 + 1, b2 - b1 - 1); // last row wins
            }
            int filled = 0;
            for (auto& r : g_cfix_sym_rows) {
                const auto it = point_by_sym.find(r.name);
                if (it != point_by_sym.end() && !it->second.empty()) {
                    r.point = it->second;
                    ++filled;
                }
            }
            g_cfix_sym_status =
                "filled point from broker SPEC for " + std::to_string(filled) +
                " row(s)";
        }
        notice(g_cfix_sym_status);
    }
    ImGui::SameLine();
    // Poin 3d: one-click "set once" — build the override from the config rows
    // plus discovery data (Security List ids by name, broker SPEC point by name)
    // and enable pass-at-START + save. The repo JSON is never rewritten; the
    // engine honours --cfix-symbols, so future STARTs need no manual import.
    if (ImGui::Button("Build from discovery##cfs_build")) {
        cfix_sym_load(cfg); // names+ids+economics from config
        // Security List ids by name (fill blanks)
        std::map<std::string, std::string> id_by_name, point_by_name;
        std::ifstream sl("state/cfix_security_list.txt", std::ios::binary);         if (sl) {
            std::string line;
            while (std::getline(sl, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty() || line[0] == '#') continue;
                const std::size_t b = line.find('|');
                if (b != std::string::npos)
                    id_by_name[line.substr(b + 1)] = line.substr(0, b);
            }
        }
        std::ifstream sp("state/broker_spec.txt", std::ios::binary);         if (sp) {
            std::string line;
            while (std::getline(sp, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                const std::size_t b1 = line.find('|');
                const std::size_t b2 =
                    b1 == std::string::npos ? std::string::npos
                                            : line.find('|', b1 + 1);
                if (b1 != std::string::npos && b2 != std::string::npos)
                    point_by_name[line.substr(0, b1)] =
                        line.substr(b1 + 1, b2 - b1 - 1); // last row wins
            }
        }
        int ids = 0, pts = 0;
        for (auto& r : g_cfix_sym_rows) {
            if (r.security_id.empty()) {
                const auto it = id_by_name.find(r.name);
                if (it != id_by_name.end()) { r.security_id = it->second; ++ids; }
            }
            const auto pt = point_by_name.find(r.name);
            if (pt != point_by_name.end() && !pt->second.empty()) {
                r.point = pt->second; ++pts;
            }
        }
        g_cfix_sym_override = true;
        g_cfix_sym_status = cfix_sym_save();
        g_cfix_sym_status += " | discovery id=" + std::to_string(ids) +
                             " point=" + std::to_string(pts);
        notice(g_cfix_sym_status);
    }
    ImGui::SameLine();
    ImGui::Checkbox("Pass at START (--cfix-symbols)", &g_cfix_sym_override);
    ImGui::SameLine();
    // Poin export: write a portable effective config to config/derived/ (never
    // overwrites, never edits the repo config). Validated before writing.
    if (ImGui::Button("Export effective config…##cfs_export")) {
        g_cfix_sym_status = cfix_export_effective(cfg);
        notice(g_cfix_sym_status);
    }
    ImGui::EndDisabled();

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (ImGui::BeginTable("##cfs_tbl", 6,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingFixedFit |
                              ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY,
                          ImVec2(avail.x > 0 ? avail.x : 0,
                                 ImGui::GetTextLineHeightWithSpacing() * 12))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("symbol", ImGuiTableColumnFlags_WidthFixed, 96);
        ImGui::TableSetupColumn("security id",
                                ImGuiTableColumnFlags_WidthFixed, 96);
        ImGui::TableSetupColumn("point", ImGuiTableColumnFlags_WidthFixed, 90);
        ImGui::TableSetupColumn("contract",
                                ImGuiTableColumnFlags_WidthFixed, 96);
        ImGui::TableSetupColumn("max spread",
                                ImGuiTableColumnFlags_WidthFixed, 90);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 26);
        ImGui::TableHeadersRow();
        int remove_at = -1;
        for (int i = 0; i < static_cast<int>(g_cfix_sym_rows.size()); ++i) {
            CfixSymRow& r = g_cfix_sym_rows[i];
            ImGui::TableNextRow();
            ImGui::PushID(i);
            ImGui::TableSetColumnIndex(0);
            ImGui::SetNextItemWidth(-FLT_MIN);
            char nb[24];
            std::snprintf(nb, sizeof(nb), "%s", r.name.c_str());
            if (ImGui::InputText("##n", nb, sizeof(nb)))
                r.name = nb;
            ImGui::TableSetColumnIndex(1);
            ImGui::SetNextItemWidth(-FLT_MIN);
            char ib[16];
            std::snprintf(ib, sizeof(ib), "%s", r.security_id.c_str());
            if (ImGui::InputText("##i", ib, sizeof(ib))) r.security_id = ib;
            ImGui::TableSetColumnIndex(2);
            ImGui::SetNextItemWidth(-FLT_MIN);
            char pb[24];
            std::snprintf(pb, sizeof(pb), "%s", r.point.c_str());
            if (ImGui::InputText("##p", pb, sizeof(pb))) r.point = pb;
            ImGui::TableSetColumnIndex(3);
            ImGui::SetNextItemWidth(-FLT_MIN);
            char cb[24];
            std::snprintf(cb, sizeof(cb), "%s", r.contract_size.c_str());
            if (ImGui::InputText("##c", cb, sizeof(cb))) r.contract_size = cb;
            ImGui::TableSetColumnIndex(4);
            ImGui::SetNextItemWidth(-FLT_MIN);
            char mb[24];
            std::snprintf(mb, sizeof(mb), "%s", r.max_spread_points.c_str());
            if (ImGui::InputText("##m", mb, sizeof(mb)))
                r.max_spread_points = mb;
            ImGui::TableSetColumnIndex(5);
            if (ImGui::SmallButton("x##rm")) remove_at = i;
            ImGui::PopID();
        }
        ImGui::EndTable();
        if (remove_at >= 0)
            g_cfix_sym_rows.erase(g_cfix_sym_rows.begin() + remove_at);
    }
    ImGui::BeginDisabled(observer);
    if (ImGui::Button("Save symbols##cfs_save")) {
        g_cfix_sym_status = cfix_sym_save();
        notice(g_cfix_sym_status);
    }
    ImGui::EndDisabled();
    if (!g_cfix_sym_status.empty())
        text_colored(kMutedFg, g_cfix_sym_status);
}

// Derive the FIX 553 Username from a SenderCompID of the form
// "<env>.<venue>.<account>" (e.g. demo.b2prime.5169647 -> "5169647").
std::string derive_username_from_sender(const std::string& sender) {
    return hft::fix_username_from_sender(sender);
}

void draw_ctrade_editor(ConnectionsPrefs& prefs, bool observer) {
    CTradeProfile& p = g_ctrade_edit.p;
    ImGui::BeginDisabled(observer);
    section_label("cTRADE ACCOUNT");
    ImGui::SameLine();
    if (ImGui::Button("+##ct_new", ImVec2(28.0f, 26.0f))) new_ctrade();
    ImGui::SameLine();
    ImGui::TextDisabled("new profile");
    // P2.4 precedence badge: make the effective source visible. A named profile
    // wins over the legacy single-profile store at START; the legacy store only
    // applies when NO profile is chosen (or for hftfeed, which has no profile).
    {
        const bool legacy = hft::connections_store_exists();
        if (g_ctrade_edit.is_new || p.name.empty()) {
            text_colored(kWarn,
                         "Source: unsaved profile (select + Save before START)");
        } else {
            text_colored(kPositive,
                         "Source: THIS profile wins at START"
                         " (over the legacy store)");
        }
        if (legacy)
            text_colored(kMutedFg,
                         "legacy connections.json present — used only when no "
                         "profile is selected");
        ImGui::TextDisabled(
            "Engine-side: `hft_mvp --print-effective` lists the winning source "
            "of every connection field.");
    }
    ImGui::Spacing();
    input_text_field("Profile name", "##ct_name", p.name);
    input_text_field("Host name", "##ct_host", p.host);
    input_port_field("Port (quote session)", "##ct_port", p.port);
    ImGui::Checkbox("Use TLS (implicit)", &p.use_ssl);
    input_password_field("Password", "##ct_password",
                         "Clear##ct_pw", p.password);
    input_text_field("SenderCompID", "##ct_sender", p.sender_comp_id);
    input_text_field("TargetCompID", "##ct_target", p.target_comp_id);
    input_text_field("SenderSubID", "##ct_sub", p.sender_sub_id);
    // Auto-derive 553 when empty, so a new profile never carries a stale
    // username that mismatches the SenderCompID ("Username does not match").
    if (p.username.empty()) {
        const std::string d = derive_username_from_sender(p.sender_comp_id);
        if (!d.empty()) p.username = d;
    }
    input_text_field("Username (553)", "##ct_user", p.username);
    ImGui::SameLine();
    if (ImGui::SmallButton("Derive from SenderCompID##ct_derive")) {
        const std::string d = derive_username_from_sender(p.sender_comp_id);
        if (!d.empty()) p.username = d;
    }
    ImGui::TextDisabled("553 must match the account in the SenderCompID "
                        "(e.g. demo.b2prime.5169647 -> 5169647).");
    ImGui::TextDisabled("The order venue still uses SenderSubID=TRADE.");
    ImGui::TextDisabled(p.use_ssl
                            ? "Implicit TLS; cFIX demo TLS port 5211."
                            : "Plain TCP; cFIX demo plain port 5201.");

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Button,
                          ImGui::ColorConvertU32ToFloat4(kAccent));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          ImGui::ColorConvertU32ToFloat4(kAccent));
    ImGui::PushStyleColor(ImGuiCol_Text,
                          ImGui::ColorConvertU32ToFloat4(kBackground));
    if (ImGui::Button(g_ctrade_edit.is_new ? "Save new profile##ct_save"
                                           : "Save changes##ct_save",
                      ImVec2(180.0f, 30.0f)))
        save_ctrade(prefs);
    ImGui::PopStyleColor(3);
    ImGui::SameLine();
    ImGui::BeginDisabled(g_ctrade_edit.is_new);
    if (ImGui::Button("Delete##ct_delete", ImVec2(100.0f, 30.0f)))
        ImGui::OpenPopup("Delete cTrade profile");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Test TCP##ct_test", ImVec2(100.0f, 30.0f))) {
        std::string detail;
        const bool ok = tcp_v4_reachable(p.host, p.port, &detail);
        g_ct_probe_state = ok ? 1 : 3;
        g_ct_probe_text = detail;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(g_fixlog_running.load());
    if (ImGui::Button(g_fixlog_running.load() ? "Testing…##ct_logon"
                                              : "Test FIX logon##ct_logon",
                      ImVec2(130.0f, 30.0f))) {
        start_fix_logon_probe(p);
        g_ct_probe_state = 2; // "running"
        g_ct_probe_text = "FIX logon test running in background…";
        g_ct_probe_detail.clear();
    }
    ImGui::EndDisabled();
    poll_fix_logon_probe();
    ImGui::EndDisabled();
    ImGui::Spacing();
    if (g_ct_probe_state != 0) {
        const ImU32 col = g_ct_probe_state == 1
                              ? kPositive
                              : (g_ct_probe_state == 2 ? kMutedFg : kNegative);
        text_colored(col, g_ct_probe_text);
        if (!g_ct_probe_detail.empty()) {
            ImGui::BeginChild("##ct_logon_out", ImVec2(0, 90), true);
            ImGui::TextUnformatted(g_ct_probe_detail.c_str());
            ImGui::EndChild();
        }
        ImGui::TextDisabled(
            "Test TCP: reachability only. Test FIX logon: real Logon over TLS "
            "on a background thread (password in-process, never on the command "
            "line) showing the server 58= reason; no trading session opens. "
            "Full log: state/fix_probe.log.");
    }
    if (!g_ctrade_edit.is_new) {
        text_colored(kMutedFg, "Editing: " + g_ctrade_edit.original);
        if (ctrade_dirty()) {
            ImGui::SameLine();
            text_colored(kWarn, "UNSAVED");
        }
    } else {
        text_colored(kWarn, "NEW - not saved yet");
    }
    if (observer)
        ImGui::TextDisabled("Observer UI: editing is disabled.");

    if (ImGui::BeginPopupModal("Delete cTrade profile", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete saved profile '%s'?",
                    g_ctrade_edit.original.c_str());
        ImGui::Spacing();
        if (ImGui::Button("Delete", ImVec2(110.0f, 30.0f))) {
            std::string error;
            if (g_store.delete_ctrade(g_ctrade_edit.original, &error)) {
                const std::string gone = g_ctrade_edit.original;
                reload_lists(prefs);
                if (!g_ctrade.empty()) select_ctrade(g_ctrade.front().name);
                else new_ctrade();
                profiles_changed();
                notice("cTrade profile deleted: " + gone);
            } else {
                notice("cTrade delete failed: " + error);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f, 30.0f)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::Spacing();
    draw_ctrade_symbols_editor(prefs, observer);
}

// Cached symbol metadata for the selected engine config. load_app_config is
// file I/O, so it runs once per resolved path, not once per frame.
struct ConfigSymbolInfo {
    std::string path;
    bool        stat_ok = false;
    std::filesystem::file_time_type mtime{};
    std::uintmax_t size = 0;
    bool        loaded = false;
    std::string mode;
    bool        discover = false;
    std::vector<std::string> symbols;
    std::vector<std::string> cfix_ids;
    std::string symbol_suffixes;  // curated broker suffixes ("m,ecn,pro")
    std::string order_venue;
    // Effective engine "live" host before a profile override: cfix_host, or
    // hftfeed_host for mode hftfeed. Used by the MP-03 pre-START check.
    std::string live_host;
    std::uint32_t slow_venue_id = 2;  // venue id of the EA/exec terminal (leg A)
};

const ConfigSymbolInfo& config_symbol_info(const std::string& path) {
    static const ConfigSymbolInfo empty;
    static ConfigSymbolInfo cached;
    if (path.empty()) return empty;
    std::error_code time_ec;
    std::error_code size_ec;
    const auto mtime = std::filesystem::last_write_time(path, time_ec);
    const auto size = std::filesystem::file_size(path, size_ec);
    const bool stat_ok = !time_ec && !size_ec;
    if (cached.path == path && cached.stat_ok == stat_ok &&
        (!stat_ok || (cached.mtime == mtime && cached.size == size)))
        return cached;
    bool loaded = false;
    const AppConfig cfg = load_app_config(path, &loaded);
    cached = ConfigSymbolInfo{};
    cached.path = path;
    cached.stat_ok = stat_ok;
    cached.mtime = mtime;
    cached.size = size;
    if (loaded) {
        cached.loaded = true;
        cached.mode = cfg.mode;
        cached.discover = cfg.cfix_discover;
        cached.symbols = split_list(cfg.symbols);
        cached.cfix_ids = split_list(cfg.cfix_symbol);
        cached.symbol_suffixes = lookup_str(cfg.raw, "symbol_suffixes", "");
        cached.order_venue = cfg.order_venue;
        cached.live_host =
            cfg.mode == "hftfeed" ? cfg.hftfeed_host : cfg.cfix_host;
    cached.slow_venue_id = cfg.slow_venue_id;
    }
    return cached;
}

std::string wire_from_cache(std::string canonical, unsigned venue,
                            std::string extra_suffixes);

bool launch_engine(ConnectionsPrefs& prefs, std::string* error) {
    poll_child();
    if (g_child.process != nullptr) {
        if (error != nullptr) *error = "an engine process is already active";
        return false;
    }
    const Mt5Profile* mt5_a = nullptr;
    const Mt4Profile* mt4_a = nullptr;
    if (prefs.exec_kind_a == 0) {
        mt5_a = find_mt5(prefs.mt5_profile_a);
        if (mt5_a == nullptr) {
            if (error != nullptr) *error = "MT5 executor A is not saved";
            return false;
        }
    } else {
        mt4_a = find_mt4(prefs.mt4_profile_a);
        if (mt4_a == nullptr) {
            if (error != nullptr) *error = "MT4 executor A is not saved";
            return false;
        }
    }
    const Mt5Profile* mt5_b = nullptr;
    const Mt4Profile* mt4_b = nullptr;
    const CTradeProfile* ctrade = nullptr;
    const std::string raw_cfg =
        prefs.strategy == 0 ? prefs.engine_cfg_one : prefs.engine_cfg_two;
    if (prefs.strategy == 1) {
        if (prefs.exec_kind_b == 0) {
            mt5_b = find_mt5(prefs.mt5_profile_b);
            if (mt5_b == nullptr) {
                if (error != nullptr) *error = "MT5 executor B is not saved";
                return false;
            }
        } else {
            mt4_b = find_mt4(prefs.mt4_profile_b);
            if (mt4_b == nullptr) {
                if (error != nullptr) *error = "MT4 executor B is not saved";
                return false;
            }
        }
        if (prefs.exec_kind_a == prefs.exec_kind_b) {
            const std::string& a_name =
                prefs.exec_kind_a == 0 ? prefs.mt5_profile_a
                                       : prefs.mt4_profile_a;
            const std::string& b_name =
                prefs.exec_kind_a == 0 ? prefs.mt5_profile_b
                                       : prefs.mt4_profile_b;
            if (b_name.empty() || a_name == b_name) {
                if (error != nullptr)
                    *error = "TwoLeg needs two different account profiles";
                return false;
            }
        }
        const std::string* a_login =
            mt5_a != nullptr ? &mt5_a->login : &mt4_a->login;
        const std::string* a_server =
            mt5_a != nullptr ? &mt5_a->server : &mt4_a->server;
        const std::string* b_login =
            mt5_b != nullptr ? &mt5_b->login : &mt4_b->login;
        const std::string* b_server =
            mt5_b != nullptr ? &mt5_b->server : &mt4_b->server;
        if (hft::same_broker_account(*a_login, *a_server, *b_login,
                                     *b_server)) {
            if (error != nullptr)
                *error = "legs A and B point at the same broker account "
                         "(login/server)";
            return false;
        }
    } else {
        if (prefs.ctrade_profile.empty()) {
            if (error != nullptr)
                *error = "select a saved cTrade profile first";
            return false;
        }
        ctrade = find_ctrade(prefs.ctrade_profile);
        if (ctrade == nullptr) {
            if (error != nullptr)
                *error = "cTrade profile is not saved";
            return false;
        }
        if (ctrade->password.empty()) {
            if (error != nullptr)
                *error = "cTrade profile has no password; edit and Save";
            return false;
        }
    }
    const std::string cfg = resolve_config(raw_cfg);
    if (cfg.empty()) {
        if (error != nullptr)
            *error = "engine config not found: " + trim_copy(raw_cfg);
        return false;
    }

    // P1d: pre-START validation from the SAME schema the engine uses. Scalar
    // range/enum violations block START (engine would exit 2); unknown keys are
    // surfaced as a warning but do not block.
    {
        bool loaded_cfg = false;
        const AppConfig pre = hft::load_app_config(cfg, &loaded_cfg);
        if (loaded_cfg) {
            std::string first;
            std::size_t bad = 0;
            for (const auto& v : hft::validate_cfg_scalars(pre.raw)) {
                if (bad == 0) first = v.key + " " + v.message;
                ++bad;
            }
            if (bad > 0) {
                if (error != nullptr)
                    *error = "config invalid (" + std::to_string(bad) +
                             " field(s)): " + first +
                             " — fix the config before START";
                return false;
            }
            const auto unknown =
                hft::lint_unknown_config_keys(pre.raw,
                                              hft::cfg_symbol_names(pre.symbols));
            if (!unknown.empty()) {
                std::string msg = "config warning: unknown key(s)";
                for (std::size_t i = 0; i < unknown.size() && i < 6; ++i)
                    msg += " " + unknown[i];
                notice(msg);
            }
            const std::string effective_host =
                (prefs.strategy == 0 && ctrade != nullptr)
                    ? ctrade->host
                    : (pre.mode == "hftfeed" ? pre.hftfeed_host
                                             : pre.cfix_host);
            const std::string auth_block =
                ea_auth_start_block(pre.mode, effective_host, pre.order_venue);
            if (!auth_block.empty()) {
                if (error != nullptr) *error = auth_block;
                return false;
            }
        }
    }

    const ConfigSymbolInfo& sym_info = config_symbol_info(cfg);
    std::string symbol_error;
    std::size_t symbol_index = 0;
    if (!select_config_symbol(sym_info.symbols, prefs.symbol, &symbol_index,
                              &symbol_error)) {
        if (error != nullptr) *error = symbol_error;
        return false;
    }
    const std::string canonical = sym_info.symbols[symbol_index];
    const bool cfix_mode =
        sym_info.mode == "cfix" || sym_info.mode == "cfix-demo";
    if (prefs.strategy == 0 && cfix_mode && !sym_info.discover &&
        symbol_index >= sym_info.cfix_ids.size()) {
        if (error != nullptr)
            *error = "config cfix_symbol has no id for " + canonical;
        return false;
    }
    // Poin 3c: if no wire was chosen, resolve it from the cached Market Watch
    // list at START (not only on panel redraw), so the EA always gets the
    // terminal's real symbol. Falls back to the canonical name if no match.
    std::string resolved_wire_a = prefs.wire_a;
    if (resolved_wire_a.empty())
        resolved_wire_a = wire_from_cache(canonical, sym_info.slow_venue_id,
                                          sym_info.symbol_suffixes);
    std::string resolved_wire_b = prefs.wire_b;
    if (prefs.strategy == 1 && resolved_wire_b.empty())
        resolved_wire_b = wire_from_cache(canonical, /*venue B*/ 3,
                                          sym_info.symbol_suffixes);
    const std::string wire_a =
        resolved_wire_a.empty() ? canonical : resolved_wire_a;
    const std::string wire_b =
        resolved_wire_b.empty() ? canonical : resolved_wire_b;
    if (!valid_wire_symbol(wire_a)) {
        if (error != nullptr) *error = "invalid venue symbol A: " + wire_a;
        return false;
    }
    if (prefs.strategy == 1 && !valid_wire_symbol(wire_b)) {
        if (error != nullptr) *error = "invalid venue symbol B: " + wire_b;
        return false;
    }
    const std::filesystem::path engine = find_engine_exe();
    if (engine.empty()) {
        if (error != nullptr)
            *error = "hft_mvp.exe not found next to hft_ui.exe";
        return false;
    }

    std::string override_path;
    std::string risk_guard_path;
    if (prefs.baseline.enabled) {
        if (!prefs.baseline.loaded || prefs.baseline.source_config != cfg) {
            std::string load_error;
            if (!load_strategy_baseline(cfg, prefs.baseline, canonical,
                                        &load_error)) {
                if (error != nullptr)
                    *error = "strategy baseline: " + load_error;
                return false;
            }
        }
        std::string write_error;
        if (!write_strategy_override(cfg, prefs.baseline, &override_path,
                                    &write_error) ||
            !write_risk_guard(prefs.baseline, &risk_guard_path,
                              &write_error)) {
            if (error != nullptr)
                *error = "baseline write: " + write_error;
            return false;
        }
        // P4: remember exactly what this START wrote so the panel can warn when
        // the live engine is running settings that no longer match the editor.
        prefs.baseline.applied_fingerprint =
            baseline_fingerprint(prefs.baseline);
    }

    std::string command = quote_arg(engine.string()) + " --config=" +
                          quote_arg(cfg) + " --symbol=" +
                          quote_arg(canonical);
    if (prefs.exec_kind_a == 0)
        command += " --mt5-profile-a=" + quote_arg(mt5_a->name);
    else
        command += " --mt4-profile-a=" + quote_arg(mt4_a->name);
    if (prefs.strategy == 0) {
        command += " --ctrade-profile=" + quote_arg(ctrade->name);
    } else if (prefs.exec_kind_b == 0) {
        command += " --mt5-profile-b=" + quote_arg(mt5_b->name);
    } else {
        command += " --mt4-profile-b=" + quote_arg(mt4_b->name);
    }
    // Always pass the effective wire symbol. An empty field means canonical,
    // and passing it explicitly prevents provider/global symbol_map entries
    // from overriding the symbol shown in this panel.
    command += " --wire-a=" + quote_arg(wire_a);
    if (prefs.strategy == 1)
        command += " --wire-b=" + quote_arg(wire_b);
    if (!override_path.empty())
        command += " --strategy-override=" + quote_arg(override_path);
    if (!risk_guard_path.empty())
        command += " --risk-guard=" + quote_arg(risk_guard_path);
    // cFIX symbols override (UI editor -> state/cfix_symbols.ini). Only for a
    // OneLeg cFIX START and only when the operator enabled + saved it.
    if (prefs.strategy == 0 && g_cfix_sym_override) {
        std::error_code fs_ec;
        const std::string ini = cfix_sym_ini_path();
        if (std::filesystem::exists(ini, fs_ec))
            command += " --cfix-symbols=" + quote_arg(ini);
    }

    const std::string log_path = state_dir() + "\\engine_ui_last.log";
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE logh = CreateFileA(log_path.c_str(),
                              GENERIC_WRITE | GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logh == INVALID_HANDLE_VALUE) {
        if (error != nullptr) *error = "cannot create engine log file";
        return false;
    }
    HANDLE nulh = CreateFileA("NUL", GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);
    if (nulh == INVALID_HANDLE_VALUE) {
        CloseHandle(logh);
        if (error != nullptr) *error = "cannot open NUL input device";
        return false;
    }

    const std::string header =
        "hft_ui -> hft_mvp (separate process)\r\ncommand: " + command +
        "\r\n\r\n";
    DWORD written = 0;
    WriteFile(logh, header.data(), static_cast<DWORD>(header.size()), &written,
              nullptr);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nulh;
    si.hStdOutput = logh;
    si.hStdError = logh;
    PROCESS_INFORMATION pi{};
    std::vector<char> mutable_cmd(command.begin(), command.end());
    mutable_cmd.push_back('\0');
    const std::string work = engine.parent_path().string();
    const BOOL ok = CreateProcessA(engine.string().c_str(), mutable_cmd.data(),
                                   nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                   nullptr, work.c_str(), &si, &pi);
    CloseHandle(logh);
    CloseHandle(nulh);
    if (ok == FALSE) {
        if (error != nullptr)
            *error = "CreateProcess failed (error " +
                     std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    g_child.process = pi.hProcess;
    g_child.pid = pi.dwProcessId;
    g_child.running = true;
    g_child.exit_code = 0;
    g_child.started_ns = now_ns();
    g_child.log_path = log_path;
    g_child.command = command;
    g_child.status = "starting ...";
    g_child.fatal.clear();
    g_stop_requested_ns = 0;
    return true;
}

bool engine_snapshot_fresh(const UiSnapshot& s, Nanos ui_now) {
    return s.ts_ns > 0 && ui_now >= static_cast<Nanos>(s.ts_ns) &&
           ui_now - static_cast<Nanos>(s.ts_ns) < 2000000000LL;
}

struct StrategyHoldState {
    ImGuiID id = 0;
    Nanos  started_ns = 0;
    bool   fired = false;
};

bool strategy_hold_button(const char* label, const ImVec2& size, float hold_s,
                          ImU32 base, ImU32 hover, ImU32 text,
                          StrategyHoldState& st) {
    ImGui::PushStyleColor(ImGuiCol_Button,
                          ImGui::ColorConvertU32ToFloat4(base));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          ImGui::ColorConvertU32ToFloat4(hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                          ImGui::ColorConvertU32ToFloat4(hover));
    ImGui::PushStyleColor(ImGuiCol_Text,
                          ImGui::ColorConvertU32ToFloat4(text));
    ImGui::Button(label, size);
    ImGui::PopStyleColor(4);

    const ImGuiID id = ImGui::GetItemID();
    bool fired = false;
    if (ImGui::IsItemActive()) {
        if (st.id != id) {
            st.id = id;
            st.started_ns = hft::now_ns();
            st.fired = false;
        }
        const double elapsed =
            static_cast<double>(hft::now_ns() - st.started_ns);
        const double need = static_cast<double>(hold_s) * 1e9;
        const float progress =
            need > 0.0
                ? static_cast<float>((std::min)(1.0, elapsed / need))
                : 1.0f;
        if (!st.fired && progress >= 1.0f) {
            st.fired = true;
            fired = true;
        }
        const ImVec2 mn = ImGui::GetItemRectMin();
        const ImVec2 mx = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(mn.x, mx.y - 3.0f),
            ImVec2(mn.x + (mx.x - mn.x) * progress, mx.y),
            IM_COL32(0xF8, 0xFA, 0xFC, 200));
    } else if (st.id == id) {
        st.id = 0;
        st.started_ns = 0;
        st.fired = false;
    }
    return fired;
}

void draw_saved_list() {
    ImGui::TextDisabled("SAVED PROFILES");
    ImGui::SetNextItemWidth(-70.0f);
    ImGui::InputTextWithHint("##saved_filter", "filter by profile name",
                             &g_saved_filter);
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear##saved_clear")) {
        g_saved_filter.clear();
    }
    ImGui::Separator();

    std::size_t mt5_shown = 0;
    for (const auto& p : g_mt5)
        if (icontains(p.name, g_saved_filter)) ++mt5_shown;
    ImGui::TextDisabled("SAVED MT5 (%zu/%zu)", mt5_shown, g_mt5.size());
    ImGui::Separator();
    if (g_mt5.empty()) {
        ImGui::TextDisabled("None yet. Press + New and Save.");
    } else if (mt5_shown == 0) {
        ImGui::TextDisabled("No saved MT5 profile matches the filter.");
    } else {
        for (std::size_t i = 0; i < g_mt5.size(); ++i) {
            const auto& p = g_mt5[i];
            if (!icontains(p.name, g_saved_filter)) continue;
            ImGui::PushID(static_cast<int>(i));
            const bool selected = !g_mt5_edit.is_new &&
                                  p.name == g_mt5_edit.original;
            if (ImGui::Selectable(p.name.c_str(), selected))
                select_mt5(p.name);
            ImGui::TextDisabled("  feeder %u  executor %u",
                                static_cast<unsigned>(p.feeder_port),
                                static_cast<unsigned>(p.executor_port));
            ImGui::PopID();
        }
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    std::size_t mt4_shown = 0;
    for (const auto& p : g_mt4)
        if (icontains(p.name, g_saved_filter)) ++mt4_shown;
    ImGui::TextDisabled("SAVED MT4 (%zu/%zu)", mt4_shown, g_mt4.size());
    ImGui::Separator();
    if (g_mt4.empty()) {
        ImGui::TextDisabled("None yet. Press + New and Save.");
    } else if (mt4_shown == 0) {
        ImGui::TextDisabled("No saved MT4 profile matches the filter.");
    } else {
        for (std::size_t i = 0; i < g_mt4.size(); ++i) {
            const auto& p = g_mt4[i];
            if (!icontains(p.name, g_saved_filter)) continue;
            ImGui::PushID(static_cast<int>(i) + 20000);
            const bool selected = !g_mt4_edit.is_new &&
                                  p.name == g_mt4_edit.original;
            if (ImGui::Selectable(p.name.c_str(), selected))
                select_mt4(p.name);
            ImGui::TextDisabled("  feeder %u  executor %u",
                                static_cast<unsigned>(p.feeder_port),
                                static_cast<unsigned>(p.executor_port));
            ImGui::PopID();
        }
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    std::size_t ctrade_shown = 0;
    for (const auto& p : g_ctrade)
        if (icontains(p.name, g_saved_filter)) ++ctrade_shown;
    ImGui::TextDisabled("SAVED cTRADE (%zu/%zu)", ctrade_shown,
                        g_ctrade.size());
    ImGui::Separator();
    if (g_ctrade.empty()) {
        ImGui::TextDisabled("None yet. Press + New and Save.");
    } else if (ctrade_shown == 0) {
        ImGui::TextDisabled("No saved cTrade profile matches the filter.");
    } else {
        for (std::size_t i = 0; i < g_ctrade.size(); ++i) {
            const auto& p = g_ctrade[i];
            if (!icontains(p.name, g_saved_filter)) continue;
            ImGui::PushID(static_cast<int>(i) + 10000);
            const bool selected = !g_ctrade_edit.is_new &&
                                  p.name == g_ctrade_edit.original;
            if (ImGui::Selectable(p.name.c_str(), selected))
                select_ctrade(p.name);
            ImGui::TextDisabled("  %s:%u", p.host.c_str(),
                                static_cast<unsigned>(p.port));
            ImGui::PopID();
        }
    }
}

void draw_fix44_placeholder() {
    section_label("FIX 4.4 - POSTPONED");
    ImGui::TextDisabled(
        "No FIX 4.4 profile is stored, decrypted, launched or sent by this "
        "build.");
    ImGui::TextDisabled(
        "The form is shown read-only so the procedure is clear. Activating "
        "this section needs its own transport/session implementation.");
    ImGui::Spacing();
    ImGui::BeginDisabled(true);
    ImGui::SameLine();
    ImGui::Button("+##fix44_add", ImVec2(30.0f, 26.0f));
    ImGui::SameLine();
    ImGui::TextDisabled("FIX 4.4 section postponed");

    static std::string fix_name;
    static std::string fix_host;
    static std::uint16_t fix_port = 0;
    static int         fix_transport = 0;
    static int         fix_protocol = 4;
    static std::string fix_sender_comp;
    static std::string fix_target_comp;
    static std::string fix_sender_sub;
    static std::string fix_target_sub;
    static std::string fix_username;
    static std::string fix_password;
    static int         fix_heartbeat = 30;

    input_text_field("Profile name", "##fix44_name", fix_name);
    input_text_field("Host", "##fix44_host", fix_host);
    input_port_field("Port", "##fix44_port", fix_port);
    ImGui::TextDisabled("Transport");
    ImGui::SetNextItemWidth(180.0f);
    ImGui::InputInt("##fix44_transport", &fix_transport);
    ImGui::Spacing();
    ImGui::TextDisabled("Protocol");
    ImGui::SetNextItemWidth(180.0f);
    ImGui::InputInt("##fix44_protocol", &fix_protocol);
    ImGui::Spacing();
    input_text_field("SenderCompID", "##fix44_sender", fix_sender_comp);
    input_text_field("TargetCompID", "##fix44_target", fix_target_comp);
    input_text_field("SenderSubID", "##fix44_sub", fix_sender_sub);
    input_text_field("TargetSubID", "##fix44_tsub", fix_target_sub);
    input_text_field("Username", "##fix44_user", fix_username);
    field_label("Password");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText("##fix44_password", &fix_password,
                     ImGuiInputTextFlags_Password);
    ImGui::Spacing();
    ImGui::TextDisabled("HeartBtInt");
    ImGui::SetNextItemWidth(130.0f);
    ImGui::InputInt("##fix44_hb", &fix_heartbeat);
    ImGui::Spacing();
    ImGui::Button("Save##fix44_save", ImVec2(120.0f, 28.0f));
    ImGui::SameLine();
    ImGui::Button("Delete##fix44_delete", ImVec2(120.0f, 28.0f));
    ImGui::EndDisabled();
    ImGui::Spacing();
    ImGui::Separator();
    // Registry rows for FIX 4.4 (Fix family, generic/hftfeed templates).
    draw_connector_registry_panel(ConnectorFamily::Fix,
                                  ConnectorProtocol::Fix44,
                                  ConnectorProtocol::Fix, true,
                                  "fix44_registry", true);
}

// Batch B2: the Feed sub-tab is a read-only viewer. It never edits engine
// config; feed wiring stays in the config file. It surfaces the registry feed
// rows plus live local listener/replay scans so the operator can see what is
// available without a second source of truth.
void draw_feed_section(bool observer) {
    section_label("FEED - MARKET DATA SOURCE (READ-ONLY)");
    ImGui::TextDisabled(
        "Configuring UDP/DPDK/Replay happens in the engine config "
        "(mode, fast_udp_port/slow_udp_port, dpdk_*, ticks_dir). This tab only "
        "inspects what is present.");
    ImGui::Spacing();
    const char* methods[] = {"UDP listeners", "Replay directory", "DPDK"};
    static int method = 0;
    ImGui::SetNextItemWidth(220.0f);
    ImGui::Combo("##feed_method", &method, methods, IM_ARRAYSIZE(methods));
    if (method == 0) {
        if (ImGui::Button("Refresh listeners##feed_refresh")) {
            g_find_status.clear();
        }
        const auto listeners = list_local_listeners();
        if (listeners.empty()) {
            ImGui::TextDisabled("No loopback UDP/TCP listeners detected.");
        } else {
            for (const auto& l : listeners)
                ImGui::TextDisabled("%s :%u", l.udp ? "udp" : "tcp",
                                    static_cast<unsigned>(l.port));
        }
    } else if (method == 1) {
        ImGui::SetNextItemWidth(-160.0f);
        ImGui::InputTextWithHint("##feed_replay", "ticks directory",
                                 &g_find_replay_path);
        ImGui::SameLine();
        if (ImGui::Button("Scan##feed_replay_scan", ImVec2(90.0f, 0.0f))) {
            std::vector<ReplayFileInfo> files;
            std::string error;
            if (!scan_replay_dir(g_find_replay_path, files, &error)) {
                notice("Replay scan failed: " + error);
            } else {
                for (const auto& f : files)
                    ImGui::TextDisabled("%-24s %-6s %llu B", f.leaf.c_str(),
                                        f.kind.c_str(),
                                        static_cast<unsigned long long>(
                                            f.bytes));
            }
        }
    } else {
        ImGui::TextDisabled(
            "DPDK is Linux-only; set dpdk_port / dpdk_eal_args in the engine "
            "config. No NIC enumeration is performed by the UI.");
    }
    ImGui::Spacing();
    ImGui::Separator();
    draw_connector_registry_panel(ConnectorFamily::NativeFeed,
                                  ConnectorProtocol::Unknown,
                                  ConnectorProtocol::Unknown, false,
                                  "feed_registry", observer);
    draw_connector_registry_panel(ConnectorFamily::Replay,
                                  ConnectorProtocol::Unknown,
                                  ConnectorProtocol::Unknown, false,
                                  "replay_registry", observer);
}

void draw_mt5_section(ConnectionsPrefs& prefs, bool observer) {
    const float avail = ImGui::GetContentRegionAvail().x;
    const float editor_w = avail > 760.0f ? 480.0f : avail * 0.58f;
    ImGui::BeginChild("mt5_editor_pane", ImVec2(editor_w, 0),
                      ImGuiChildFlags_Borders);
    draw_mt5_editor(prefs, observer);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("mt5_saved_pane", ImVec2(0, 0),
                      ImGuiChildFlags_Borders);
    draw_saved_list();
    ImGui::EndChild();
    ImGui::Spacing();
    ImGui::Separator();
    // Registry rows for MT5 (EA protocol). Read-only reference.
    draw_connector_registry_panel(ConnectorFamily::Ea,
                                  ConnectorProtocol::Mt5Ea,
                                  ConnectorProtocol::Unknown, true,
                                  "mt5_registry", observer);
}

void draw_mt4_section(ConnectionsPrefs& prefs, bool observer) {
    const float avail = ImGui::GetContentRegionAvail().x;
    const float editor_w = avail > 760.0f ? 480.0f : avail * 0.58f;
    ImGui::BeginChild("mt4_editor_pane", ImVec2(editor_w, 0),
                      ImGuiChildFlags_Borders);
    draw_mt4_editor(prefs, observer);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("mt4_saved_pane", ImVec2(0, 0),
                      ImGuiChildFlags_Borders);
    draw_saved_list();
    ImGui::EndChild();
    ImGui::Spacing();
    ImGui::Separator();
    draw_connector_registry_panel(ConnectorFamily::Ea,
                                  ConnectorProtocol::Mt4Ea,
                                  ConnectorProtocol::Unknown, true,
                                  "mt4_registry", observer);
}

void draw_ctrade_section(ConnectionsPrefs& prefs, bool observer) {
    const float avail = ImGui::GetContentRegionAvail().x;
    const float editor_w = avail > 760.0f ? 480.0f : avail * 0.58f;
    ImGui::BeginChild("ct_editor_pane", ImVec2(editor_w, 0),
                      ImGuiChildFlags_Borders);
    draw_ctrade_editor(prefs, observer);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("ct_saved_pane", ImVec2(0, 0),
                      ImGuiChildFlags_Borders);
    draw_saved_list();
    ImGui::EndChild();
    ImGui::Spacing();
    ImGui::Separator();
    // cTrader registry: Open API (CTrader family) and cTrader FIX (Fix family).
    draw_connector_registry_panel(ConnectorFamily::CTrader,
                                  ConnectorProtocol::Unknown,
                                  ConnectorProtocol::Unknown, false,
                                  "ct_registry_api", observer);
    draw_connector_registry_panel(ConnectorFamily::Fix,
                                  ConnectorProtocol::CFix,
                                  ConnectorProtocol::CTraderFix, true,
                                  "ct_registry_fix", observer);
}

bool mt5_combo(const char* label, const char* id, std::string& selected) {
    ImGui::TextDisabled("%s", label);
    ImGui::SetNextItemWidth(380.0f);
    const char* preview =
        selected.empty() ? "select a saved MT5 profile" : selected.c_str();
    bool changed = false;
    if (ImGui::BeginCombo(id, preview)) {
        if (g_mt5.empty()) ImGui::TextDisabled("No saved MT5 profiles");
        for (const auto& p : g_mt5) {
            const bool active = p.name == selected;
            if (ImGui::Selectable(p.name.c_str(), active)) {
                if (!active) changed = true;
                selected = p.name;
            }
            if (active) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

bool ctrade_combo(const char* label, const char* id,
                  std::string& selected) {
    if (label != nullptr && label[0] != '\0')
        ImGui::TextDisabled("%s", label);
    // Fit inside the 320px account-profile column; a wider combo pushes the
    // chevron under the next column and makes the dropdown look unclickable.
    ImGui::SetNextItemWidth(300.0f);
    const char* preview =
        selected.empty() ? "select a saved cTrade profile" : selected.c_str();
    bool changed = false;
    if (ImGui::BeginCombo(id, preview)) {
        if (g_ctrade.empty()) ImGui::TextDisabled("No saved cTrade profiles");
        for (const auto& p : g_ctrade) {
            const bool active = p.name == selected;
            if (ImGui::Selectable(p.name.c_str(), active)) {
                if (!active) changed = true;
                selected = p.name;
            }
            if (active) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

bool executor_combo(const char* id, int& kind, std::string& name_a,
                    std::string& name_b) {
    const std::string* cur = kind == 0 ? &name_a : &name_b;
    const std::string preview =
        cur->empty()
            ? std::string("select a saved profile")
            : std::string(kind == 0 ? "MT5 / " : "MT4 / ") + *cur;
    bool changed = false;
    ImGui::SetNextItemWidth(300.0f);
    if (ImGui::BeginCombo(id, preview.c_str())) {
        ImGui::TextDisabled("MT5");
        for (const auto& p : g_mt5) {
            const bool active = kind == 0 && p.name == *cur;
            if (ImGui::Selectable(("MT5 / " + p.name).c_str(), active)) {
                kind = 0;
                name_a = p.name;
                changed = true;
            }
            if (active) ImGui::SetItemDefaultFocus();
        }
        ImGui::Separator();
        ImGui::TextDisabled("MT4");
        for (const auto& p : g_mt4) {
            const bool active = kind == 1 && p.name == *cur;
            if (ImGui::Selectable(("MT4 / " + p.name).c_str(), active)) {
                kind = 1;
                name_b = p.name;
                changed = true;
            }
            if (active) ImGui::SetItemDefaultFocus();
        }
        if (g_mt5.empty() && g_mt4.empty())
            ImGui::TextDisabled("No saved MT5/MT4 profiles");
        ImGui::EndCombo();
    }
    return changed;
}

// Wire-symbol picker for one leg. The terminal's own Market Watch answer is
// the only suggestion source: every broker spells the same instrument
// differently, so a canonical config string must never be offered as a venue
// symbol (it would silently point orders at the wrong chart). With no answer
// yet, the explicit "type it manually" field is the fallback.
// `out_of_list` reports a chosen name the terminal does not expose, which the
// caller blocks START on: guessing a broker suffix is how an order lands on the
// wrong instrument.
void wire_symbol_picker(const char* id, const char* hint,
                        std::string& value, const std::string& canonical,
                        const hft::UiSymbolVenue* live, bool live_fresh,
                        bool* out_of_list, bool locked) {
    if (out_of_list != nullptr) *out_of_list = false;
    const bool have_names = live != nullptr && live->complete != 0 &&
                            live->count > 0;
    if (have_names && !value.empty() && out_of_list != nullptr)
        *out_of_list = !hft::ui_symbol_venue_has(*live, value.c_str());

    ImGui::BeginDisabled(locked);
    ImGui::SetNextItemWidth(220.0f);
    const char* preview =
        value.empty() ? (canonical.empty() ? "(select)" : canonical.c_str())
                      : value.c_str();
    // Always a combo, live list or not: the field must read as a dropdown.
    if (ImGui::BeginCombo(id, preview)) {
        if (have_names) {
            ImGui::TextDisabled(live_fresh ? "TERMINAL (%d)"
                                           : "LAST SEEN (%d) - engine offline",
                                live->count);
            for (int i = 0; i < live->count; ++i) {
                const char* name = live->names[i];
                if (name[0] == '\0') continue;
                const bool active = value == name;
                if (ImGui::Selectable(name, active)) value = name;
                if (active) ImGui::SetItemDefaultFocus();
            }
        } else {
            ImGui::TextDisabled("TERMINAL LIST UNAVAILABLE - type it below");
        }
        ImGui::EndCombo();
    }
    if (!have_names) {
        // Never seen a terminal answer for this venue: manual entry is the
        // only honest fallback, with its own ID so the combo keeps working.
        ImGui::SetNextItemWidth(220.0f);
        const std::string edit_id = std::string(id) + "_manual";
        if (ImGui::InputTextWithHint(edit_id.c_str(),
                                     hint != nullptr ? hint : "type manually",
                                     &value))
            ; // typing is the explicit fallback when the list is missing
    }
    ImGui::EndDisabled();
    if (out_of_list != nullptr && *out_of_list)
        text_colored(kNegative,
                     std::string("not in terminal Market Watch: ") + value);
}

// cTrade symbol picker. The dropdown must read as the instrument name
// (e.g. "XAUUSDs"), never the numeric FIX SecurityID: the FIX id stays in the
// config `cfix_symbol` list and is what the engine resolves for sorting. When a
// live cFIX snapshot is present we prefer those names; otherwise we fall back
// to the configured `symbols` list so the field is still a working dropdown.
// Returns true when the caller should persist the (name) selection.
bool cfix_symbol_picker(const char* id, const std::string& canonical,
                        const std::vector<std::string>& names,
                        const std::vector<std::string>& fix_ids,
                        const hft::UiSymbolVenue* live, bool live_fresh,
                        std::string& selected, bool locked) {
    bool changed = false;
    ImGui::BeginDisabled(locked);
    ImGui::SetNextItemWidth(220.0f);
    const char* preview =
        selected.empty() ? (canonical.empty() ? "(select)" : canonical.c_str())
                         : selected.c_str();
    if (ImGui::BeginCombo(id, preview)) {
        const bool have_live = live != nullptr && live->complete != 0 &&
                               live->count > 0;
        if (have_live) {
            ImGui::TextDisabled(live_fresh ? "cFIX QUOTES (%d)"
                                           : "LAST SEEN (%d) - engine offline",
                                live->count);
            // Map each subscribed wire id back to a friendly name where the
            // config pairs it; otherwise show the raw wire id honestly.
            for (int i = 0; i < live->count; ++i) {
                const char* wire = live->names[i];
                if (wire[0] == '\0') continue;
                std::string label = wire;
                for (std::size_t k = 0; k < fix_ids.size() && k < names.size();
                     ++k)
                    if (fix_ids[k] == wire) {
                        label = names[k];
                        break;
                    }
                const bool active = selected == label;
                if (ImGui::Selectable(label.c_str(), active)) {
                    if (!active) changed = true;
                    selected = label;
                }
                if (active) ImGui::SetItemDefaultFocus();
            }
        } else {
            ImGui::TextDisabled("CONFIG SYMBOLS");
            for (std::size_t k = 0; k < names.size(); ++k) {
                const bool active = selected == names[k];
                std::string label = names[k];
                if (k < fix_ids.size() && !fix_ids[k].empty())
                    label += "  (FIX " + fix_ids[k] + ")";
                if (ImGui::Selectable(label.c_str(), active)) {
                    if (!active) changed = true;
                    selected = names[k];
                }
                if (active) ImGui::SetItemDefaultFocus();
            }
            if (names.empty())
                ImGui::TextDisabled("no symbols in config");
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    return changed;
}

// Broker-suffix auto-match (P6): when a live terminal list is available and
// exactly one entry is a variant of the canonical base symbol, pick it as the
// wire name. If zero or more than one match, leave the field untouched so the
// operator chooses (the engine would reject a guessed, wrong chart).
bool auto_match_wire(const hft::UiSymbolVenue* live, bool live_fresh,
                     const std::string& canonical,
                     const std::string& extra_suffixes, std::string& wire) {
    if (!live_fresh || live == nullptr || live->complete == 0 ||
        live->count <= 0 || canonical.empty())
        return false;
    // 1) Exact base symbol wins. If the terminal actually lists "XAUUSD", use
    //    it verbatim — never substitute a suffix variant (XAUUSDs) from a
    //    different broker/session. This is the Market Watch name the EA chart
    //    trades.
    for (int i = 0; i < live->count; ++i) {
        const char* name = live->names[i];
        if (name[0] == '\0') continue;
        if (canonical == name) {
            if (wire == canonical) return false;
            wire = canonical;
            return true;
        }
    }
    // 2) Otherwise exactly one suffix variant (e.g. XAUUSD.m) and no plain
    //    base: accept it. More than one variant = ambiguous, do not guess.
    const char* only = nullptr;
    int matches = 0;
    for (int i = 0; i < live->count; ++i) {
        const char* name = live->names[i];
        if (name[0] == '\0') continue;
        if (!hft::symbol_variant_of(canonical, name, extra_suffixes)) continue;
        only = name;
        ++matches;
        if (matches > 1) return false;
    }
    if (matches != 1 || only == nullptr) return false;
    if (wire == only) return false;
    wire = only;
    return true;
}

// Poin 3c: at START, resolve the wire symbol from the cached Market Watch list
// (%LOCALAPPDATA%\hft-platform\symbol_cache.txt, USM1 lines) so a launch never
// sends a stale/empty wire just because the panel was not redrawn. Uses the same
// conservative auto_match_wire (exact base wins; a single suffix variant only if
// ambiguous-free). Returns the matched wire (empty if none).
std::string wire_from_cache(std::string canonical, unsigned venue,
                            std::string extra_suffixes) {
    std::ifstream in((std::filesystem::path(state_dir()) / "symbol_cache.txt")
                         .string());
    if (!in) return {};
    // Rebuild a UiSymbolVenue from the matching USM1 line for this venue.
    static hft::UiSymbolVenue row; // reused scratch
    row = hft::UiSymbolVenue{};
    std::string line;
    bool found = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("USM1|", 0) != 0) continue;
        const auto f1 = line.find('|', 5);
        if (f1 == std::string::npos) continue;
        const auto f2 = line.find('|', f1 + 1);
        if (f2 == std::string::npos) continue;
        const auto f3 = line.find('|', f2 + 1);
        if (f3 == std::string::npos) continue;
        const std::uint32_t row_venue =
            static_cast<std::uint32_t>(std::strtoul(
                line.substr(5, f1 - 5).c_str(), nullptr, 10));
        if (row_venue != venue) continue;
        row.venue_id = row_venue;
        row.complete = line.substr(f1 + 1, f2 - f1 - 1) == "0" ? 0 : 1;
        row.count = 0;
        const std::string names = f3 + 1 < line.size() ? line.substr(f3 + 1)
                                                       : std::string();
        std::size_t s = 0;
        while (s <= names.size() &&
               row.count < static_cast<std::int32_t>(hft::kUiSymbolsPerVenue)) {
            const std::size_t c = names.find(',', s);
            const std::string nm = names.substr(
                s, c == std::string::npos ? std::string::npos : c - s);
            if (!nm.empty()) {
                std::snprintf(row.names[row.count], hft::kUiSymbolNameLen, "%s",
                              nm.c_str());
                ++row.count;
            }
            if (c == std::string::npos) break;
            s = c + 1;
        }
        found = true;
        break;
    }
    if (!found || row.count <= 0) return {};
    std::string wire;
    if (auto_match_wire(&row, /*live_fresh=*/true, canonical, extra_suffixes,
                        wire))
        return wire;
    return {};
}

void draw_strategy_panel(const UiSnapshot& snapshot, const UiMetaBlob& meta,
                         const hft::UiSymbolsBlob& symbols,
                         bool symbols_fresh,
                         bool live, bool meta_fresh, bool has_meta,
                         bool observer, bool can_control,
                         hft::UiControls* controls, Nanos ui_now,
                         ConnectionsPrefs& prefs) {
    (void)has_meta;

    section_label("STRATEGY TRADING");
    if (prefs.strategy == 0)
        ImGui::TextDisabled("OneLeg: cTrade quote feed + one EA execution leg.");
    else
        ImGui::TextDisabled("TwoLeg: two broker legs, A and B. cTrade is not used.");

    const bool engine_live = live && engine_snapshot_fresh(snapshot, ui_now);
    const bool locked = observer || engine_live || g_child.process != nullptr;
    ImGui::BeginDisabled(locked);
    ImGui::Spacing();
    field_label("Engine config path");
    ImGui::SetNextItemWidth(-1.0f);
    std::string& cfg =
        prefs.strategy == 0 ? prefs.engine_cfg_one : prefs.engine_cfg_two;
    if (ImGui::InputText("##strategy_cfg", &cfg)) prefs.dirty = true;
    ImGui::EndDisabled();
    const std::string resolved = resolve_config(cfg);
    if (resolved.empty())
        text_colored(kNegative, "config not found: " + trim_copy(cfg));
    else
        text_colored(kPositive, "config: " + resolved);

    const ConfigSymbolInfo& sym_info = config_symbol_info(resolved);
    const bool one_leg = prefs.strategy == 0;
    const bool cfix_mode =
        sym_info.mode == "cfix" || sym_info.mode == "cfix-demo";
    std::string symbol_error;
    std::size_t symbol_index = 0;
    std::string canonical;
    if (!resolved.empty() && sym_info.loaded) {
        std::string select_error;
        if (!hft::select_config_symbol(sym_info.symbols, prefs.symbol,
                                       &symbol_index, &select_error)) {
            // The config symbol is no longer editable here (the per-leg field
            // is the broker's spelling). A stale saved value from another
            // config must not block the panel, so fall back to the config's
            // first symbol and persist that choice.
            if (!sym_info.symbols.empty() && !prefs.symbol.empty()) {
                prefs.symbol = sym_info.symbols.front();
                prefs.dirty = true;
                symbol_index = 0;
                canonical = sym_info.symbols.front();
                notice("config symbol reset to " + canonical);
            } else {
                symbol_error = select_error;
            }
        } else {
            canonical = sym_info.symbols[symbol_index];
        }
        if (symbol_error.empty() && one_leg && cfix_mode &&
            !sym_info.discover && symbol_index >= sym_info.cfix_ids.size())
            symbol_error = "config cfix_symbol has no id for " + canonical;
        if (!symbol_error.empty()) canonical.clear();
    }
    // A venue symbol belongs to the instrument, not to the strategy. When the
    // canonical symbol changes, clear both wire fields so the old terminal
    // name cannot remap ticks or orders for the new instrument.
    if (!canonical.empty()) {
        if (!prefs.wire_base_symbol.empty() &&
            prefs.wire_base_symbol != canonical &&
            (!prefs.wire_a.empty() || !prefs.wire_b.empty())) {
            prefs.wire_a.clear();
            prefs.wire_b.clear();
            prefs.dirty = true;
            notice("venue symbols reset for " + canonical);
        }
        prefs.wire_base_symbol = canonical;
    }

    ImGui::Spacing();
    ImGui::BeginDisabled(locked);
    if (sym_info.loaded) {
        // The strategy symbol selects which config block (`engines`, venues,
        // contract size) drives the pair. It is config-owned, not typed here:
        // the per-leg field below is the broker's wire spelling.
        ImGui::TextDisabled("config symbol: %s",
                            canonical.empty()
                                ? (sym_info.symbols.empty()
                                       ? "(none)"
                                       : sym_info.symbols.front().c_str())
                                : canonical.c_str());
    }
    ImGui::EndDisabled();
    if (!symbol_error.empty()) text_colored(kNegative, symbol_error);

    // Strategy type is CONFIG-ONLY (AGENTS.md: not an override field). Show the
    // configured value read-only so the operator can see momentum vs ml_alpha
    // (and know ml_alpha is not yet selectable here) without ever writing it.
    {
        const auto sit = prefs.baseline.symbols.find(canonical.empty()
                                                         ? prefs.baseline.symbol
                                                         : canonical);
        const std::string eng =
            sit != prefs.baseline.symbols.end() ? sit->second.engines : "";
        section_label("STRATEGY TYPE (config-only)");
        // Only cross-venue types remain valid (single-venue retired).
        const char* items[] = {"momentum", "twoleg", "multileg", "leadlag",
                               "leadlag_persistence"};
        int cur = 0;
        for (int i = 0; i < 5; ++i)
            if (eng == items[i]) { cur = i; break; }
        ImGui::BeginDisabled(true); // never editable here
        ImGui::SetNextItemWidth(220);
        ImGui::Combo("##strategy_type", &cur, items, 5);
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (eng.empty())
            ImGui::TextDisabled("no <SYM>.engines in config");
        else
            ImGui::TextDisabled("configured: %s", eng.c_str());
        if (eng == "leadlag_persistence") {
            if (!prefs.baseline.leadlag_persistence_enabled)
                text_colored(kWarn,
                             "leadlag_persistence_enabled=false in the engine "
                             "config; START will be refused until it is true.");
            else
                ImGui::TextDisabled(
                    "leadlag_persistence feature flag is enabled.");
        }
        ImGui::TextDisabled(
            "Change this in the engine config (<SYM>.engines). ml_alpha needs "
            "<SYM>.ml_model and a trained model; it is not toggleable from the "
            "UI yet.");
    }

    section_label("ACCOUNT PROFILES");
    if (!symbols_fresh) {
        bool any_names = false;
        for (std::uint32_t i = 0;
             i < symbols.venue_count && i < hft::kUiSymbolVenues; ++i)
            if (symbols.venues[i].complete != 0 &&
                symbols.venues[i].count > 0)
                any_names = true;
        text_colored(kWarn,
                     any_names
                         ? "last known Market Watch list - start the engine to "
                           "refresh it"
                         : "live terminal symbol list unavailable - type the "
                           "venue symbol or start the engine with its EA "
                           "attached");
    }
    bool wire_a_out_of_list = false;
    bool wire_b_out_of_list = false;
    // P6: auto-pick the broker's wire name for the canonical symbol when the
    // terminal list has exactly one variant. Only touches the NEXT START prefs.
    if (one_leg || prefs.strategy == 1) {
        const std::string sfx =
            config_symbol_info(resolved).symbol_suffixes;
        if (auto_match_wire(hft::ui_symbols_find_venue(symbols, 2),
                            symbols_fresh, canonical, sfx, prefs.wire_a))
            prefs.dirty = true;
        if (!one_leg &&
            auto_match_wire(hft::ui_symbols_find_venue(symbols, 3),
                            symbols_fresh, canonical, sfx, prefs.wire_b))
            prefs.dirty = true;
    }
    if (ImGui::BeginTable("##strategy_legs", 3,
                          ImGuiTableFlags_SizingFixedFit |
                              ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("leg", ImGuiTableColumnFlags_WidthFixed,
                                110.0f);
        ImGui::TableSetupColumn("account profile",
                                ImGuiTableColumnFlags_WidthFixed, 320.0f);
        ImGui::TableSetupColumn("symbol",
                                ImGuiTableColumnFlags_WidthFixed, 240.0f);
        ImGui::TableHeadersRow();

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Broker A");
        ImGui::TableNextColumn();
        ImGui::BeginDisabled(locked);
        if (executor_combo("##exec_a", prefs.exec_kind_a,
                           prefs.mt5_profile_a, prefs.mt4_profile_a))
            prefs.dirty = true;
        ImGui::EndDisabled();
        ImGui::TableNextColumn();
        // The picker stays usable while the engine is live: it only edits the
        // UI prefs used by the NEXT START, never the running engine's wire.
        wire_symbol_picker(
            "##wire_a", canonical.c_str(),
            prefs.wire_a, canonical,
            hft::ui_symbols_find_venue(symbols, 2), symbols_fresh,
            &wire_a_out_of_list, observer);

        if (!one_leg) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Broker B");
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(locked);
            if (executor_combo("##exec_b", prefs.exec_kind_b,
                               prefs.mt5_profile_b, prefs.mt4_profile_b))
                prefs.dirty = true;
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            wire_symbol_picker(
                "##wire_b", canonical.c_str(),
                prefs.wire_b, canonical,
                hft::ui_symbols_find_venue(symbols, 3), symbols_fresh,
                &wire_b_out_of_list, observer);
        } else {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("cTrade");
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(locked);
            if (ctrade_combo("", "##strat_ctrade", prefs.ctrade_profile))
                prefs.dirty = true;
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            // The cFIX quote session is a FIX venue: its "Market Watch" is the
            // wire keys (55=) it subscribed (engine publishes them under the
            // fast venue). Offer those live; when the list is unavailable the
            // picker falls back to a manual entry field (consistent with MT4/MT5).
            const hft::UiSymbolVenue* cfix_live =
                symbols_fresh ? hft::ui_symbols_find_venue(
                                    symbols, cfix_mode ? 1 : 2)
                              : nullptr;
            // Show the instrument name, not the FIX SecurityID. The FIX id
            // stays in config `cfix_symbol` and still drives sorting; the
            // selection here only changes `prefs.symbol`.
            if (cfix_symbol_picker("##cfix_sym", canonical, sym_info.symbols,
                                   sym_info.cfix_ids, cfix_live, symbols_fresh,
                                   prefs.symbol, observer)) {
                prefs.dirty = true;
            }
            if (!sym_info.loaded) {
                text_colored(kWarn,
                             "config not found - set a valid oneleg config");
            }
        }
        ImGui::EndTable();
    }

    const Mt5Profile* a5 =
        prefs.exec_kind_a == 0 ? find_mt5(prefs.mt5_profile_a) : nullptr;
    const Mt4Profile* a4 =
        prefs.exec_kind_a == 1 ? find_mt4(prefs.mt4_profile_a) : nullptr;
    const Mt5Profile* b5 =
        prefs.exec_kind_b == 0 ? find_mt5(prefs.mt5_profile_b) : nullptr;
    const Mt4Profile* b4 =
        prefs.exec_kind_b == 1 ? find_mt4(prefs.mt4_profile_b) : nullptr;
    const CTradeProfile* c = find_ctrade(prefs.ctrade_profile);
    const std::string* a_login = a5 != nullptr ? &a5->login
                               : a4 != nullptr ? &a4->login
                                               : nullptr;
    const std::string* a_server = a5 != nullptr ? &a5->server
                                : a4 != nullptr ? &a4->server
                                                : nullptr;
    const std::string* b_login = b5 != nullptr ? &b5->login
                               : b4 != nullptr ? &b4->login
                                               : nullptr;
    const std::string* b_server = b5 != nullptr ? &b5->server
                                : b4 != nullptr ? &b4->server
                                                : nullptr;
    const bool same_account =
        !one_leg && a_login != nullptr && b_login != nullptr &&
        hft::same_broker_account(*a_login, *a_server, *b_login, *b_server);
    if (a5 != nullptr)
        ImGui::Text("A: MT5 %s | feeder %u | executor %u", a5->name.c_str(),
                    static_cast<unsigned>(a5->feeder_port),
                    static_cast<unsigned>(a5->executor_port));
    else if (a4 != nullptr)
        ImGui::Text("A: MT4 %s | feeder %u | executor %u | EA "
                    "EA bridge; attach in terminal (loopback only)",
                    a4->name.c_str(),
                    static_cast<unsigned>(a4->feeder_port),
                    static_cast<unsigned>(a4->executor_port));
    if (!one_leg) {
        if (b5 != nullptr)
            ImGui::Text("B: MT5 %s | feeder %u | executor %u",
                        b5->name.c_str(),
                        static_cast<unsigned>(b5->feeder_port),
                        static_cast<unsigned>(b5->executor_port));
        else if (b4 != nullptr)
            ImGui::Text("B: MT4 %s | feeder %u | executor %u | EA "
                        "EA bridge; attach in terminal (loopback only)",
                        b4->name.c_str(),
                        static_cast<unsigned>(b4->feeder_port),
                        static_cast<unsigned>(b4->executor_port));
    }
    if (one_leg && c != nullptr)
        ImGui::Text("cTrade: %s | %s:%u | %s -> %s | %s", c->name.c_str(),
                    c->host.c_str(), static_cast<unsigned>(c->port),
                    c->sender_sub_id.c_str(), c->sender_comp_id.c_str(),
                    c->target_comp_id.c_str());
    if (one_leg && c != nullptr && c->password.empty())
        text_colored(kNegative, "cTrade password is empty - Start is blocked.");
    if (!one_leg && prefs.exec_kind_a == prefs.exec_kind_b &&
        prefs.exec_kind_a == 0 && prefs.mt5_profile_a == prefs.mt5_profile_b)
        text_colored(kNegative,
                     "TwoLeg needs two different account profiles.");
    if (!one_leg && prefs.exec_kind_a == prefs.exec_kind_b &&
        prefs.exec_kind_a == 1 && prefs.mt4_profile_a == prefs.mt4_profile_b)
        text_colored(kNegative,
                     "TwoLeg needs two different account profiles.");
    if (same_account)
        text_colored(kNegative,
                     "TwoLeg legs A and B point at the same broker account "
                     "(login/server).");
    const std::string wire_a_out =
        prefs.wire_a.empty() ? canonical : prefs.wire_a;
    const std::string wire_b_out =
        prefs.wire_b.empty() ? canonical : prefs.wire_b;
    std::string wire_error;
    if (!wire_a_out.empty() && !hft::valid_wire_symbol(wire_a_out))
        wire_error = "venue symbol A must be 1..11 chars of [A-Za-z0-9._#-]";
    if (!one_leg && wire_error.empty() && !wire_b_out.empty() &&
        !hft::valid_wire_symbol(wire_b_out))
        wire_error = "venue symbol B must be 1..11 chars of [A-Za-z0-9._#-]";
    // A name the terminal does not expose is a hard block while the live list
    // is present: starting would send orders for an instrument the broker may
    // not have (or a different one with a lookalike suffix).
    if (wire_error.empty() && wire_a_out_of_list)
        wire_error = "venue symbol A '" + wire_a_out +
                     "' is not in the terminal Market Watch list";
    if (!one_leg && wire_error.empty() && wire_b_out_of_list)
        wire_error = "venue symbol B '" + wire_b_out +
                     "' is not in the terminal Market Watch list";
    if (!wire_error.empty()) text_colored(kNegative, wire_error);

    // Reload the baseline only when the selected config changes; P1 loads
    // every symbol, so the edited-symbol selection survives a redraw. A manual
    // symbol typo never triggers a reload (the config a typo names is empty).
    if (!resolved.empty() &&
        prefs.baseline.source_config != resolved) {
        std::string load_error;
        if (!load_strategy_baseline(resolved, prefs.baseline, canonical,
                                    &load_error))
            prefs.baseline.error = load_error;
    } else if (prefs.baseline.loaded &&
               prefs.baseline.symbols.count(prefs.baseline.symbol) == 0) {
        // The edited symbol disappeared (config edited on disk): fall back to
        // the first configured symbol rather than mutating an unknown one.
        prefs.baseline.symbol = prefs.baseline.symbols.empty()
                                    ? std::string{}
                                    : prefs.baseline.symbols.begin()->first;
    }

    ImGui::Spacing();
    if (engine_live) {
        text_colored(kPositive, "ENGINE LIVE - profile selection is locked.");
        if (meta_fresh && meta.engine_count > 0)
            ImGui::TextDisabled("engine %s | %s | account %s", meta.mode,
                                meta.env,
                                meta.account[0] ? meta.account : "-");
    } else if (g_child.running) {
        text_colored(kWarn, "ENGINE STARTING - profile selection is locked.");
    } else if (g_child.process != nullptr) {
        text_colored(kWarn, g_child.status);
    } else {
        text_colored(kMutedFg, "ENGINE OFFLINE");
    }

    // MP-03 pre-START: refuse a LIVE EA launch without a token before spawning
    // the engine, and tell the operator exactly what to set. The engine would
    // exit 2 with the same guard; blocking here keeps "START did nothing" from
    // looking like a UI failure.
    std::string ea_auth_block;
    if (!observer && !engine_live && g_child.process == nullptr &&
        sym_info.loaded && sym_info.order_venue == "ea" &&
        (!one_leg || c != nullptr)) {
        const std::string& effective_host =
            (one_leg && c != nullptr) ? c->host : sym_info.live_host;
        ea_auth_block = ea_auth_start_block(sym_info.mode, effective_host,
                                            sym_info.order_venue);
    }

    std::string block;
    std::string baseline_block;
    if (!resolved.empty() && prefs.baseline.enabled) {
        std::string baseline_error;
        if (!prefs.baseline.loaded)
            baseline_block = "Strategy baseline is not loaded; reload it.";
        else if (!baseline_values_ok(prefs.baseline, &baseline_error))
            baseline_block = "Strategy baseline: " + baseline_error;
    }
    if (observer)
        block = "Observer UI cannot start the engine.";
    else if (engine_live)
        block = "An engine is already live. Stop it before starting a profile.";
    else if (g_child.process != nullptr)
        block = "The engine process launched by this UI is still active.";
    else if (!resolved.empty() && !symbol_error.empty())
        block = symbol_error;
    else if (!wire_error.empty())
        block = wire_error;
    else if (a5 == nullptr && a4 == nullptr)
        block = "Select and Save an account profile for broker A first.";
    else if (!one_leg && b5 == nullptr && b4 == nullptr)
        block = "TwoLeg needs an account profile for broker B.";
    else if (!one_leg && prefs.exec_kind_a == prefs.exec_kind_b &&
             ((prefs.exec_kind_a == 0 &&
               prefs.mt5_profile_a == prefs.mt5_profile_b) ||
              (prefs.exec_kind_a == 1 &&
               prefs.mt4_profile_a == prefs.mt4_profile_b)))
        block = "TwoLeg needs two different account profiles.";
    else if (same_account)
        block = "TwoLeg legs A and B point at the same broker account "
                "(login/server).";
    else if (one_leg && prefs.ctrade_profile.empty())
        block = "Select and Save a cTrade profile first.";
    else if (one_leg && c != nullptr && c->password.empty())
        block = "cTrade password is empty; edit the profile and Save.";
    else if (!ea_auth_block.empty())
        block = ea_auth_block;
    else if (!baseline_block.empty())
        block = baseline_block;
    else if (resolved.empty())
        block = "Engine config path does not exist.";

    ImGui::Spacing();
    ImGui::BeginDisabled(!block.empty());
    ImGui::PushStyleColor(ImGuiCol_Button,
                          ImGui::ColorConvertU32ToFloat4(kAccent));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          ImGui::ColorConvertU32ToFloat4(kAccent));
    ImGui::PushStyleColor(ImGuiCol_Text,
                          ImGui::ColorConvertU32ToFloat4(kBackground));
    if (ImGui::Button("START TRADING##start_trading",
                      ImVec2(240.0f, 42.0f))) {
        std::string error;
        if (launch_engine(prefs, &error)) {
            g_restart_required = false;
            g_engine_active = true;
            notice("engine launched by UI (PID " +
                   std::to_string(g_child.pid) + ")");
            prefs.dirty = true;
        } else {
            notice("start failed: " + error);
        }
    }
    ImGui::PopStyleColor(3);
    ImGui::EndDisabled();
    const bool stop_ready =
        can_control && !observer && controls != nullptr &&
        (engine_live || g_child.running);
    std::int64_t net_micro = 0;
    for (std::size_t i = 0; i < hft::kUiSymSlots; ++i)
        if (snapshot.sym[i].active != 0)
            net_micro += snapshot.sym[i].net_lots;
    const bool flat_now =
        net_micro == 0 && snapshot.proc_open_tickets == 0;

    ImGui::SameLine();
    ImGui::BeginDisabled(!stop_ready);
    static StrategyHoldState stop_hold;
    if (strategy_hold_button("STOP TRADING##stop_trading",
                             ImVec2(240.0f, 42.0f), 0.8f, kNegative,
                             IM_COL32(0xB9, 0x1C, 0x1C, 255), kForeground,
                             stop_hold)) {
        controls->push_command(hft::UiCmdEngineShutdown);
        g_stop_requested_ns = now_ns();
        notice("STOP requested - positions stay open at the broker");
    }
    ImGui::EndDisabled();
    if (!stop_ready)
        text_colored(kMutedFg, "STOP is available while an engine is live.");

    if (g_stop_requested_ns != 0) {
        const Nanos age = now_ns() - g_stop_requested_ns;
        if (age >= 0 && age < 8000000000LL) {
            ImGui::SameLine();
            text_colored(kWarn, "waiting for engine exit ...");
            if (!flat_now)
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kWarn),
                    "positions stay open at the broker - exits stop with "
                    "the engine");
        } else if (g_child.process != nullptr) {
            ImGui::TextDisabled("Engine child did not exit within 8 s.");
            static StrategyHoldState force_hold;
            if (strategy_hold_button(
                    "FORCE TERMINATE (UI child)##force_term",
                    ImVec2(240.0f, 34.0f), 0.8f, kNegative,
                    IM_COL32(0xB9, 0x1C, 0x1C, 255), kForeground,
                    force_hold)) {
                TerminateProcess(g_child.process, 1);
                CloseHandle(g_child.process);
                g_child.process = nullptr;
                g_child.running = false;
                g_child.status = "force terminated by UI";
                g_child.fatal.clear();
                g_stop_requested_ns = 0;
                notice("engine child force terminated");
            }
            text_colored(kMutedFg,
                         "This path skips preset and venue-stat saves.");
        } else if (engine_live) {
            ImGui::SameLine();
            text_colored(kWarn,
                         "STOP not acknowledged yet; stop the engine process "
                         "manually (Ctrl+C).");
        } else {
            g_stop_requested_ns = 0;
        }
    }

    if (!block.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        text_colored(kWarn, block);
        ImGui::PopTextWrapPos();
    } else if (!resolved.empty() && prefs.baseline.loaded) {
        ImGui::SameLine();
        char baseline_note[160] = {};
        const SymbolBaseline& note_bl = selected_baseline(prefs.baseline);
        std::snprintf(
            baseline_note, sizeof(baseline_note),
            "baseline %s | gap %.2f | spread %.2f | lot %.2f",
            prefs.baseline.enabled ? "ON" : "OFF",
            note_bl.min_gap_points,
            note_bl.max_spread_points, note_bl.lot);
        text_colored(prefs.baseline.enabled ? kMutedFg : kWarn, baseline_note);
    }

    ImGui::Spacing();
    ImGui::Separator();
    if (resolved.empty()) {
        section_label("STRATEGY BASELINE");
        text_colored(kMutedFg, "Select a valid engine config to load the baseline.");
    } else {
        if (!prefs.baseline.loaded && !prefs.baseline.error.empty())
            text_colored(kNegative, "baseline: " + prefs.baseline.error);

        char header[384] = {};
        const SymbolBaseline& hdr_bl = selected_baseline(prefs.baseline);
        std::snprintf(
            header, sizeof(header),
            "STRATEGY BASELINE | %s | gap %.2f | spread %.2f | lot %.2f | "
            "target %.2f | TP %.2f | SL %.2f | %s###bl_section",
            prefs.baseline.symbol.c_str(), hdr_bl.min_gap_points,
            hdr_bl.max_spread_points, hdr_bl.lot,
            hdr_bl.combined_target_points,
            hdr_bl.tp_points, hdr_bl.sl_points,
            hdr_bl.exit_mode.c_str());

        if (ImGui::CollapsingHeader(header)) {
            ImGui::TextDisabled(
                "Runtime override at START; the repo config is never modified.");
            // P1: pick which symbol to edit. The override written at START
            // covers every symbol, so edits accumulate per symbol.
            if (!prefs.baseline.symbols.empty()) {
                ImGui::SetNextItemWidth(220.0f);
                if (ImGui::BeginCombo("##bl_symbol", prefs.baseline.symbol.c_str())) {
                    for (const auto& [sym, values] : prefs.baseline.symbols) {
                        (void)values;
                        const bool active = sym == prefs.baseline.symbol;
                        if (ImGui::Selectable(sym.c_str(), active)) {
                            prefs.baseline.symbol = sym;
                            prefs.dirty = true;
                        }
                        if (active) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                ImGui::TextDisabled(
                    "config symbol to edit (%d)",
                    static_cast<int>(prefs.baseline.symbols.size()));
                if (prefs.baseline.symbols.size() == 1) {
                    ImGui::TextDisabled(
                        "This config defines one symbol; the override applies "
                        "to it.");
                }
            }
            if (ImGui::CollapsingHeader(
                    "RISK GUARD (baseline)",
                    ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::TextDisabled(
                    "Explicit hard caps; not strategy alpha. Written to "
                    "risk_guard.ini at START.");
                const auto guard_double = [&](const char* label, double* v,
                                              const char* tip) {
                    ImGui::SetNextItemWidth(180.0f);
                    if (ImGui::InputDouble(label, v, 0.0, 0.0, "%.4f"))
                        prefs.dirty = true;
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
                };
                const auto guard_int = [&](const char* label, int* v,
                                           const char* tip) {
                    ImGui::SetNextItemWidth(180.0f);
                    if (ImGui::InputInt(label, v))
                        prefs.dirty = true;
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
                };
                guard_double("Max daily loss", &prefs.baseline.risk_max_daily_loss,
                             "Account-currency daily loss circuit breaker.");
                guard_double("Max position (lots)",
                             &prefs.baseline.risk_max_position,
                             "Global |net position| cap per symbol.");
                guard_int("Max orders/hour",
                          &prefs.baseline.risk_max_orders_per_hour,
                          "Rate cap per symbol.");
                guard_int("Min order spacing (s)",
                          &prefs.baseline.risk_min_order_spacing_sec,
                          "Minimum seconds between accepted orders.");
                guard_int("Max open positions",
                          &prefs.baseline.risk_max_open_positions,
                          "Open engine slots per symbol.");
                guard_double("Max spread slow (pt)",
                             &prefs.baseline.risk_max_spread_slow_points,
                             "Risk-layer default spread cap.");
                guard_double("Max notional", &prefs.baseline.risk_max_notional,
                             "Per-order account-currency cap; 0 = off.");
            }
            // P4 restart banner: the engine only reads the override at process
            // start, so any edit is pending until the next START. While live,
            // edits cannot take effect at all.
            if (prefs.baseline.loaded) {
                const bool pending =
                    baseline_fingerprint(prefs.baseline) !=
                    prefs.baseline.applied_fingerprint;
                if (engine_live) {
                    text_colored(
                        kWarn,
                        "ENGINE LIVE: baseline edits are saved for the next "
                        "START, not this run.");
                } else if (pending) {
                    text_colored(
                        kWarn,
                        "Changes pending: press START to write "
                        "strategy_override.ini and apply them.");
                } else {
                    text_colored(kMutedFg,
                                 "Baseline matches the last START.");
                }
            }
            ImGui::BeginDisabled(!prefs.baseline.loaded);
            // Only bind to a real loaded entry; a missing/unknown symbol uses a
            // local fallback so a redraw never mutates the per-symbol map with
            // default rows that could later be written over real config values.
            SymbolBaseline fallback{};
            SymbolBaseline& cur =
                (prefs.baseline.loaded &&
                 prefs.baseline.symbols.count(prefs.baseline.symbol) != 0)
                    ? prefs.baseline.symbols[prefs.baseline.symbol]
                    : fallback;

            // P4 source badge: append cfg/risk/override after a field label.
            const auto lit_cur = prefs.baseline.loaded_values.find(
                prefs.baseline.symbol);
            const SymbolBaseline& loaded_cur =
                lit_cur == prefs.baseline.loaded_values.end()
                    ? cur
                    : lit_cur->second;
            const bool spread_risk =
                prefs.baseline.max_spread_from_risk.count(
                    prefs.baseline.symbol) != 0 &&
                prefs.baseline.max_spread_from_risk.at(
                    prefs.baseline.symbol);
            const auto badge = [&](const char* field, double current,
                                   double loaded) {
                const char* src = field_source(field, current, loaded,
                                               spread_risk);
                ImGui::SameLine();
                const ImU32 col = std::string(src) == "override"
                                      ? kPositive
                                      : (std::string(src) == "risk" ? kWarn
                                                                    : kMutedFg);
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(col), "[%s]",
                                   src);
            };

            // Show only the parameters the selected symbol's strategy uses, so
            // an operator cannot set (and be confused by) irrelevant fields.
            const std::string eng = cur.engines; // "<SYM>.engines"
            const auto has = [&](const char* name) {
                return eng.find(name) != std::string::npos;
            };
            const bool show_twoleg = has("twoleg") || has("multileg");
            const bool show_oneleg = !show_twoleg;
            const bool oneleg_momentum = has("momentum");
            const bool oneleg_meanrev = has("meanrev");
            const bool oneleg_ml = has("ml_alpha");
            const bool oneleg_llp = has("leadlag_persistence");
            static bool bl_advanced = false;

            // Strategy-aware 2-column parameter table: only the fields the
            // selected symbol's strategy uses are shown, so an operator cannot
            // (mis)set an irrelevant parameter. The table gets its own scroll
            // child because the Strategy Trading page also contains the engine
            // summary, account profiles and START controls above it.
            const float bl_avail_h = ImGui::GetContentRegionAvail().y;
            const float bl_scroll_h =
                std::clamp(bl_avail_h + 240.0f, 360.0f, 560.0f);
            ImGui::BeginChild("##bl_scroll", ImVec2(0, bl_scroll_h), true,
                              ImGuiWindowFlags_AlwaysVerticalScrollbar);
            if (ImGui::BeginTable("##bl_grid", 2,
                                  ImGuiTableFlags_SizingFixedFit |
                                      ImGuiTableFlags_PadOuterX)) {
                ImGui::TableSetupColumn(
                    "label", ImGuiTableColumnFlags_WidthFixed, 300.0f);
                ImGui::TableSetupColumn(
                    "value", ImGuiTableColumnFlags_WidthFixed, 190.0f);

                // Scope tags: [G] general/sizing, [E] entry, [X] exit,
                // [1L] OneLeg, [2L] TwoLeg, [ADV] shown under Show advanced.
                const auto row_label = [&](const char* text, const char* tip,
                                           const char* tags = nullptr) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("%s", text);
                    if (tip != nullptr && ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", tip);
                    if (tags != nullptr && tags[0] != '\0') {
                        ImGui::SameLine();
                        ImGui::TextColored(
                            ImGui::ColorConvertU32ToFloat4(kMutedFg),
                            "%s", tags);
                    }
                    ImGui::TableSetColumnIndex(1);
                    ImGui::SetNextItemWidth(-1.0f);
                };
                const auto num = [&](const char* text, double* v,
                                     const char* fmt, const char* tip,
                                     const char* tags = nullptr) {
                    row_label(text, tip, tags);
                    if (ImGui::InputDouble(
                            (std::string("##i") + text).c_str(), v, 0.0, 0.0,
                            fmt))
                        prefs.dirty = true;
                };
                const auto integer = [&](const char* text, int* v,
                                         const char* tip,
                                         const char* tags = nullptr) {
                    row_label(text, tip, tags);
                    if (ImGui::InputInt(
                            (std::string("##i") + text).c_str(), v, 0, 0))
                        prefs.dirty = true;
                };
                const auto check = [&](const char* text, bool* v,
                                       const char* tip,
                                       const char* tags = nullptr) {
                    row_label(text, tip, tags);
                    if (ImGui::Checkbox(
                            (std::string("##c") + text).c_str(), v))
                        prefs.dirty = true;
                };
                // Group header spanning both columns (Fase 3): a compact
                // section divider so the long field list reads as
                // General / Entry / Exit.
                const auto group = [&](const char* title) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::Spacing();
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(kMagenta), "%s", title);
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextDisabled("");
                };

                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextDisabled(
                    "Tags: [G] general  [E] entry  [X] exit  [1L] OneLeg  "
                    "[2L] TwoLeg  [ADV] advanced");
                ImGui::TableSetColumnIndex(1);
                ImGui::TextDisabled("");

                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextDisabled("Show advanced");
                ImGui::TableSetColumnIndex(1);
                ImGui::Checkbox("##bl_adv", &bl_advanced);
                ImGui::SameLine();
                ImGui::TextDisabled("(governance & protection)");

                group("GENERAL / SIZING");
                row_label("Engines", "Read-only strategy type from <SYM>.engines.",
                          "[G]");
                ImGui::TextDisabled("%s",
                                    cur.engines.empty() ? "(config default)"
                                                        : cur.engines.c_str());
                num("Lot", &cur.lot, "%.2f", "Position size (0.01 step).",
                    "[G]");
                num("Max position (lots)", &cur.risk_max_position, "%.2f",
                    "Per-symbol hard cap; raising above the global cap "
                    "requires max_notional > 0.",
                    "[RISK]");
                num("Max notional", &cur.risk_max_notional, "%.2f",
                    "Per-symbol per-order notional cap; 0 = off.",
                    "[RISK]");
                if (show_oneleg && (oneleg_meanrev || oneleg_ml))
                    integer("Window", &cur.window,
                            "Rolling lookback for meanrev/ml_alpha.", "[G][1L]");
                if (show_twoleg)
                    integer("Pair slots", &cur.pair_slots,
                            "Number of concurrent pairs (1..8).", "[G][2L]");

                group("ENTRY");
                num("Min gap (pt)", &cur.min_gap_points, "%.2f",
                    "Entry threshold: minimum fast-vs-slow gap in points.",
                    "[E]");
                num("Max spread (pt)", &cur.max_spread_points, "%.2f",
                    "Skip entries when the leg spread exceeds this.", "[E]");
                if (show_oneleg) {
                    num("Commission (pt)", &cur.commission_points, "%.2f",
                        "Round-trip commission added to the entry threshold.",
                        "[E][1L]");
                    row_label("Signal price",
                              "mid/mid = stable signal on spread spikes; "
                              "tradable = fast bid / slow ask.",
                              "[E][1L]");
                    if (ImGui::BeginCombo("##bl_sig_mode",
                                          cur.signal_mode == 0
                                              ? "mid/mid (recommended)"
                                              : "tradable bid/ask")) {
                        if (ImGui::Selectable("mid/mid (recommended)",
                                              cur.signal_mode == 0)) {
                            cur.signal_mode = 0;
                            prefs.dirty = true;
                        }
                        if (ImGui::Selectable("tradable bid/ask",
                                              cur.signal_mode == 1)) {
                            cur.signal_mode = 1;
                            prefs.dirty = true;
                        }
                        ImGui::EndCombo();
                    }
                }
                if (oneleg_llp) {
                    num("Slippage buffer (pt)", &cur.slippage_buffer_points,
                        "%.2f",
                        "Extra edge required for expected entry slippage.",
                        "[E][1L/LLP]");
                    integer("Persist prints", &cur.persist_prints,
                            "Fast prints in the same direction required before "
                            "entry.",
                            "[E][1L/LLP]");
                    integer("Persist window (ms)", &cur.persist_window_ms,
                            "Maximum span for the required persistent prints.",
                            "[E][1L/LLP]");
                    integer("Quote max age (ms)", &cur.quote_max_age_ms,
                            "Reject entries when either venue quote is older "
                            "than this.",
                            "[E][1L/LLP]");
                }
                if (show_twoleg)
                    num("Pair confirm (ms)", &cur.pair_confirm_ms, "%.0f",
                        "Require the same cheap leg to persist this long "
                        "before entry.",
                        "[E][2L]");
                row_label("Entry order type",
                          "market | limit | stop | postonly", "[E]");
                if (ImGui::BeginCombo("##bl_entry_type",
                                      cur.entry_order_type.c_str())) {
                    const char* types[] = {"market", "limit", "stop",
                                           "postonly"};
                    for (int i = 0; i < 4; ++i) {
                        const bool active = cur.entry_order_type == types[i];
                        if (ImGui::Selectable(types[i], active)) {
                            cur.entry_order_type = types[i];
                            prefs.dirty = true;
                        }
                        if (active) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                num("Entry limit off (pt)", &cur.entry_limit_offset_points,
                    "%.2f", "Limit order offset from the reference price.",
                    "[E]");
                if (oneleg_momentum)
                    num("Momentum entry (pt)", &cur.momentum_entry_points,
                        "%.2f",
                        "Require the fast impulse to move >= this many points "
                        "in the trade direction before entry (0 = off).",
                        "[E][1L/MOM]");
                if (oneleg_momentum && bl_advanced) {
                    num("Min fast move (pt)", &cur.min_gap_fast_points,
                        "%.2f",
                        "Fast venue must move >= this many points in the trade "
                        "direction over Fast ticks (0 = off).",
                        "[E][1L/MOM][ADV]");
                    integer("Fast ticks", &cur.gap_fast_ticks,
                            "Lookback ticks for Min fast move.",
                            "[E][1L/MOM][ADV]");
                    num("Min fast coef", &cur.min_fast_coef, "%.2f",
                        "Fast must be responsible for >= this share (0..1) of "
                        "the gap move (0 = off).",
                        "[E][1L/MOM][ADV]");
                    num("Fast spread spike x", &cur.max_fast_spread_ratio,
                        "%.2f",
                        "Block entry when fast spread >= N x its rolling "
                        "average (0 = off).",
                        "[E][1L/MOM][ADV]");
                    num("Slow spread spike x", &cur.max_slow_spread_ratio,
                        "%.2f",
                        "Block entry when slow spread >= N x its rolling "
                        "average (0 = off).",
                        "[E][1L/MOM][ADV]");
                }

                group("EXIT");
                // Exit mode decides which exit fields are relevant. Fields
                // belonging to another mode are not rendered at all, so the
                // operator cannot confuse TP/SL with momentum/at_mean exits.
                row_label("Exit mode",
                          oneleg_llp
                              ? "tpsl (leadlag_persistence)"
                              : (show_twoleg
                                     ? "tpsl | at_mean | combined_gap | momentum"
                                     : "tpsl | at_mean | momentum"),
                          "[X]");
                {
                    const char* all_modes[] = {"combined_gap", "at_mean",
                                               "tpsl", "momentum"};
                    const char* oneleg_modes[] = {"at_mean", "tpsl",
                                                  "momentum"};
                    const char* llp_modes[] = {"tpsl"};
                    const char* const* list =
                        oneleg_llp ? llp_modes
                                   : (show_twoleg ? all_modes : oneleg_modes);
                    const int count = oneleg_llp ? 1 : (show_twoleg ? 4 : 3);
                    int idx = 0;
                    for (int i = 0; i < count; ++i)
                        if (cur.exit_mode == list[i]) idx = i;
                    if (ImGui::BeginCombo("##bl_exit", list[idx])) {
                        for (int i = 0; i < count; ++i) {
                            const bool active = idx == i;
                            if (ImGui::Selectable(list[i], active)) {
                                cur.exit_mode = list[i];
                                prefs.dirty = true;
                            }
                            if (active) ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                }

                const bool mode_tpsl = cur.exit_mode == "tpsl";
                const bool mode_at_mean = cur.exit_mode == "at_mean";
                const bool mode_momentum = cur.exit_mode == "momentum";
                const bool mode_combined = cur.exit_mode == "combined_gap";
                // TP/SL also appear when the broker safety bracket is enabled,
                // because the bracket needs both levels even if the primary
                // exit is at_mean/momentum.
                const bool show_tp_sl =
                    show_oneleg && (mode_tpsl || cur.broker_tp_sl_enabled);

                if (show_tp_sl) {
                    num("TP (pt)", &cur.tp_points, "%.2f",
                        "OneLeg take-profit in points (tpsl / broker bracket).",
                        "[X][1L]");
                    num("SL (pt)", &cur.sl_points, "%.2f",
                        "OneLeg stop-loss in points (tpsl / broker bracket).",
                        "[X][1L]");
                    row_label("Exit anchor",
                              "entry = measure from fill; signal = measure from "
                              "signal price (needs EA + journal).",
                              "[X][1L]");
                    if (ImGui::BeginCombo("##bl_anchor",
                                          cur.tp_sl_anchor.c_str())) {
                        const char* anchors[] = {"entry", "signal"};
                        for (int i = 0; i < 2; ++i) {
                            const bool active =
                                cur.tp_sl_anchor == anchors[i];
                            if (ImGui::Selectable(anchors[i], active)) {
                                cur.tp_sl_anchor = anchors[i];
                                prefs.dirty = true;
                            }
                            if (active) ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                }
                if (oneleg_llp)
                    num("Lead decay (pt)", &cur.lead_decay_points, "%.2f",
                        "Close when the favourable fast-vs-slow lead decays "
                        "to this many points or less (0 = off).",
                        "[X][1L/LLP]");
                if (show_oneleg && mode_at_mean)
                    num("Exit dev (pt)", &cur.exit_dev_points, "%.2f",
                        "at_mean exit band: close when the strategy deviation "
                        "is within +/- this many points.", "[X][1L]");
                if (show_oneleg && oneleg_momentum && mode_momentum) {
                    num("Momentum exit (pt)", &cur.momentum_exit_points,
                        "%.2f",
                        "Close when fast momentum reverses against the open "
                        "position by >= this many points (0 = off).",
                        "[X][1L/MOM]");
                    integer("Momentum window (ms)", &cur.momentum_window_ms,
                            "Momentum measurement window in milliseconds.",
                            "[X][1L/MOM]");
                    num("Gap widen SL (pt)", &cur.exit_gap_widen_points,
                        "%.2f",
                        "Cut when the fast-slow gap widens this many points "
                        "against the position. 0 = auto min gap in momentum "
                        "mode; -1 disables.", "[X][1L/MOM]");
                }
                if (show_oneleg && oneleg_momentum && mode_at_mean)
                    num("Gap widen SL (pt)", &cur.exit_gap_widen_points,
                        "%.2f",
                        "Optional gap-based safety stop for at_mean; 0 = off.",
                        "[X][1L/MOM][ADV]");
                if (show_twoleg && mode_combined) {
                    num("Combined target (pt)", &cur.combined_target_points,
                        "%.2f", "TwoLeg pair exit target (combined gap).",
                        "[X][2L]");
                    num("Leg TP (pt)", &cur.leg_tp_points, "%.2f",
                        "Per-leg TP that arms the combined exit.", "[X][2L]");
                    num("Leg SL (pt)", &cur.leg_sl_points, "%.2f",
                        "Per-leg SL that arms the combined exit.", "[X][2L]");
                }
                if (show_twoleg) {
                    num("Pair TP (money)", &cur.pair_tp_money, "%.2f",
                        "Combined money take-profit for the pair.", "[X][2L]");
                    num("Pair SL (money)", &cur.pair_sl_money, "%.2f",
                        "Combined money stop for the pair.", "[X][2L]");
                }

                if (bl_advanced) {
                    group("EXIT / ADVANCED");
                    integer("Time stop (s)", &cur.close_after_sec,
                            "Force-close N seconds after entry fill (0 = off).",
                            "[X][ADV]");
                    num("Min hold (s)", &cur.min_hold_sec, "%.2f",
                        "Minimum time before a TP-style exit may fire.",
                        "[X][ADV]");
                    num("Rand close from (s)", &cur.random_close_from_sec,
                        "%.2f", "Randomised-close window lower bound.",
                        "[X][ADV]");
                    num("Rand close to (s)", &cur.random_close_to_sec,
                        "%.2f", "Randomised-close window upper bound.",
                        "[X][ADV]");
                    check("Protect SL from hold", &cur.protect_sl_from_hold,
                          "Stop-loss bypasses MinOrderTime/random close.",
                          "[X][ADV]");

                    check("Smart close", &cur.smart_close_enabled,
                          "Close immediately when entry slippage consumes the "
                          "edge.", "[X][ADV]");
                    if (cur.smart_close_enabled) {
                        num("Smart close slip %", &cur.smart_close_slippage_pct,
                            "%.1f",
                            "Entry slippage share of edge that triggers the "
                            "close (1..100).", "[X][ADV]");
                        check("Adjust TP/SL after slip",
                              &cur.smart_close_adjust_tpsl,
                              "Shift the surviving target by the entry slip.",
                              "[X][ADV]");
                    }

                    if ((show_oneleg && oneleg_momentum) ||
                        (show_twoleg && cur.pair_slots <= 1)) {
                        check("Close gap", &cur.use_close_gap,
                              "Active gap-convergence exit (A4).",
                              show_oneleg ? "[X][1L/MOM][ADV]"
                                          : "[X][2L][ADV]");
                        if (cur.use_close_gap) {
                            num("Close gap (pt)", &cur.close_gap_points,
                                "%.2f",
                                "Close when the gap converges to this many "
                                "points.", "[X][ADV]");
                            num("Close gap delay (ms)",
                                &cur.close_gap_start_delay_ms, "%.0f",
                                "Wait this long after entry before the gap "
                                "exit.", "[X][ADV]");
                        }
                    }

                    if (show_oneleg && oneleg_momentum) {
                        row_label("Exit spread gate",
                                  "OneLeg momentum always gates TP/gap on its "
                                  "exit spread; SL is never gated.",
                                  "[X][1L/MOM][ADV]");
                        ImGui::TextDisabled("always on");
                        num("Exit fast spike x",
                            &cur.exit_max_fast_spread_ratio, "%.2f",
                            "Hold TP/gap while fast spread >= N x its average "
                            "(0 = off).", "[X][1L/MOM][ADV]");
                        num("Exit slow spike x",
                            &cur.exit_max_slow_spread_ratio, "%.2f",
                            "Hold TP/gap while slow spread >= N x its average "
                            "(0 = off).", "[X][1L/MOM][ADV]");
                    } else {
                        check("Exit spread gate", &cur.use_exit_spread_gate,
                              "Hold TP/gap when a leg spread is abnormally "
                              "wide; SL is never gated.", "[X][ADV]");
                    }

                    if (show_oneleg && !has("hidden")) {
                        group("EXIT / BROKER PROTECTION [1L]");
                        check("Broker TP/SL", &cur.broker_tp_sl_enabled,
                              "Send a broker-side safety bracket after entry "
                              "(PROTECT).", "[X][1L][ADV]");
                        if (cur.broker_tp_sl_enabled) {
                            num("Broker TP pad (pt)",
                                &cur.broker_tp_pad_points, "%.2f",
                                "Extra distance added to broker TP.",
                                "[X][1L][ADV]");
                            num("Broker SL pad (pt)",
                                &cur.broker_sl_pad_points, "%.2f",
                                "Extra distance added to broker SL.",
                                "[X][1L][ADV]");
                            num("Breakeven (pt)", &cur.breakeven_points,
                                "%.2f",
                                "Move broker SL to entry after this profit.",
                                "[X][1L][ADV]");
                            num("Trailing (pt)", &cur.trailing_points,
                                "%.2f",
                                "Keep broker SL this many points behind the "
                                "best price.", "[X][1L][ADV]");
                            num("Trailing step (pt)",
                                &cur.trailing_step_points, "%.2f",
                                "Minimum SL improvement before re-sending.",
                                "[X][1L][ADV]");
                            integer("Protect throttle (ms)",
                                    &cur.protect_throttle_ms,
                                    "Minimum interval between PROTECT updates "
                                    "(50..5000).", "[X][1L][ADV]");
                        }
                    }
                } // bl_advanced
                ImGui::EndTable();
            }
            ImGui::EndChild();
            ImGui::EndDisabled();
        }

        if (ImGui::Checkbox("Apply baseline at START##bl_apply",
                            &prefs.baseline.enabled))
            prefs.dirty = true;
        ImGui::SameLine();
        if (ImGui::Button("Reload from config##bl_reload")) {
            std::string load_error;
            if (!load_strategy_baseline(resolved, prefs.baseline, canonical,
                                        &load_error))
                notice("baseline reload failed: " + load_error);
            else
                notice("baseline reloaded from " + resolved);
        }
        ImGui::SameLine();
        // Explicit save: write strategy_override.ini now (same file START
        // writes) so the preset persists without starting the engine.
        if (ImGui::Button("Save preset##bl_save")) {
            std::string ov_path, save_err;
            if (!write_strategy_override(resolved, prefs.baseline, &ov_path,
                                        &save_err))
                notice("save failed: " + save_err);
            else
                notice("preset saved to " + ov_path);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Write the current per-symbol values to "
                              "strategy_override.ini (persists across restart). "
                              "START also writes this file; this button does it "
                              "without launching the engine.");

        // One-click presets for the symbol's asset class, so trading EURUSD vs
        // XAUUSD does not require filling every point-scaled field by hand.
        ImGui::TextDisabled("Apply asset-class preset to this symbol:");
        ImGui::SameLine();
        const auto apply_class = [&](const char* label, double gap,
                                     double spread, double tp, double sl) {
            if (ImGui::SmallButton(label)) {
                SymbolBaseline& t = prefs.baseline.symbols[canonical];
                t.min_gap_points = gap;
                t.max_spread_points = spread;
                t.tp_points = tp;
                t.sl_points = sl;
                prefs.dirty = true;
            }
            ImGui::SameLine();
        };
        apply_class("Forex (EURUSD/GBP…)", 8, 15, 40, 80);
        apply_class("Gold (XAUUSD)", 30, 150, 150, 600);
        apply_class("Crypto (BTC/ETH)", 300, 2000, 800, 2000);
        ImGui::NewLine();
        if (!prefs.baseline.enabled)
            text_colored(kMutedFg,
                         "Baseline override is off: START uses the config file unchanged.");
    }

    ImGui::Spacing();
    if (!resolved.empty()) {
        ImGui::TextDisabled(
            "The selected config is passed by absolute path; this UI never "
            "runs a second hft_mvp while a live bridge is present.");
    }
    if (g_child.process != nullptr || !g_child.log_path.empty()) {
        ImGui::Spacing();
        if (g_child.process != nullptr) {
            const std::uint64_t elapsed =
                static_cast<std::uint64_t>((ui_now - g_child.started_ns) /
                                           1000000000LL);
            ImGui::Text("Engine child: PID %lu | %llu s",
                        static_cast<unsigned long>(g_child.pid),
                        static_cast<unsigned long long>(elapsed));
        } else {
            ImGui::TextDisabled("Last engine child: %s",
                                g_child.status.c_str());
        }
        if (!g_child.log_path.empty())
            ImGui::TextDisabled("log: %s", g_child.log_path.c_str());
        if (!g_child.command.empty())
            ImGui::TextDisabled("argv: %s", g_child.command.c_str());
        if (!g_child.fatal.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            text_colored(kNegative, "Last FATAL: " + g_child.fatal);
            ImGui::PopTextWrapPos();
        }
    }
    if (!meta_fresh) {
        ImGui::TextDisabled(has_meta ? "Engine metadata is stale."
                                     : "No engine metadata (OFFLINE).");
    }
}

void draw_connections_impl(const UiSnapshot& snapshot, const UiMetaBlob& meta,
                           bool live, bool meta_fresh, bool has_meta,
                           bool observer, bool can_control, Nanos ui_now,
                           ConnectionsPrefs& prefs) {
    init_state(prefs);
    poll_child();
    const bool engine_fresh = live && engine_snapshot_fresh(snapshot, ui_now);
    g_engine_active = engine_fresh || g_child.process != nullptr;
    if (!g_engine_active) g_restart_required = false;

    ImGui::TextUnformatted("Connections");
    ImGui::SameLine();
    if (observer)
        ImGui::TextDisabled("- OBSERVER (editing disabled)");
    else
        ImGui::TextDisabled("- MT5 / MT4 / cTrade account profiles");
    ImGui::TextDisabled(
        "Open hft_ui.exe only. Engine START/STOP lives in Strategy Trading; "
        "this UI never becomes the trading engine.");
    ImGui::TextDisabled(
        "Passwords are DPAPI-encrypted outside the repo. The engine receives "
        "profile names, never secrets in argv.");
    if (g_store.root().empty())
        text_colored(kNegative, "Profile store root is unavailable.");
    else
        ImGui::TextDisabled("Store: %s", g_store.root().c_str());
    ImGui::TextDisabled("FIX 4.4: POSTPONED");

    if (!g_notice.empty() && ui_now >= g_notice_ns &&
        ui_now - g_notice_ns < 9000000000LL) {
        ImGui::Spacing();
        text_colored(kInfo, g_notice);
    }
    if (g_restart_required) {
        ImGui::Spacing();
        text_colored(kWarn,
                    "RESTART REQUIRED - profile store changed while the "
                    "engine is running.");
        ImGui::TextDisabled(
            g_child.process != nullptr
                ? "Stop this engine from Strategy Trading (STOP TRADING), "
                  "then press START TRADING there to load the new profile "
                  "and ports."
                : "Engine-first workflow: restart hft_mvp manually, then "
                  "attach this UI or START TRADING from Strategy Trading "
                  "with the new profile.");
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    const int requested_tab = g_open_tab;
    g_open_tab = 0;
    if (ImGui::BeginTabBar("connections_tabs",
                           ImGuiTabBarFlags_FittingPolicyScroll)) {
        if (ImGui::BeginTabItem(
                "MT5", nullptr, requested_tab == 1
                                   ? ImGuiTabItemFlags_SetSelected
                                   : 0)) {
            draw_mt5_section(prefs, observer);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(
                "cTrade", nullptr, requested_tab == 2
                                       ? ImGuiTabItemFlags_SetSelected
                                       : 0)) {
            draw_ctrade_section(prefs, observer);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(
                "MT4", nullptr, requested_tab == 3
                                  ? ImGuiTabItemFlags_SetSelected
                                  : 0)) {
            draw_mt4_section(prefs, observer);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Catalogue (S1)")) {
            draw_catalogue_tab(observer);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("FIX 4.4 - postponed")) {
            draw_fix44_placeholder();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Feed")) {
            draw_feed_section(observer);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

} // namespace

void draw_connections_tab(const UiSnapshot& snapshot, const UiMetaBlob& meta,
                          bool live, bool meta_fresh, bool has_meta,
                          bool observer, bool can_control,
                          std::uint64_t ui_now, ConnectionsPrefs& prefs) {
    draw_connections_impl(snapshot, meta, live, meta_fresh, has_meta,
                          observer, can_control,
                          static_cast<Nanos>(ui_now), prefs);
}

void draw_strategy_tab(const UiSnapshot& snapshot, const UiMetaBlob& meta,
                       const hft::UiSymbolsBlob& symbols,
                       bool symbols_fresh, bool live, bool meta_fresh,
                       bool has_meta, bool observer, bool can_control,
                       hft::UiControls* controls, std::uint64_t ui_now,
                       ConnectionsPrefs& prefs) {
    init_state(prefs);
    poll_child();
    const bool engine_fresh = live &&
        engine_snapshot_fresh(snapshot, static_cast<Nanos>(ui_now));
    g_engine_active = engine_fresh || g_child.process != nullptr;
    if (!g_engine_active) g_restart_required = false;
    if (!live && g_child.process == nullptr) g_stop_requested_ns = 0;

    ImGui::TextUnformatted("Strategy Trading");
    ImGui::SameLine();
    if (observer)
        ImGui::TextDisabled("- OBSERVER (read-only)");
    else
        ImGui::TextDisabled("- OneLeg / TwoLeg execution");
    ImGui::TextDisabled(
        "One symbol per leg: the strategy symbol is a config `symbols` entry, "
        "the venue symbol is what the broker terminal quotes.");
    ImGui::TextDisabled(
        "STOP TRADING asks the engine to shut down gracefully. It never "
        "flattens positions and never sends a broker order.");
    if (!g_notice.empty() && ui_now >= g_notice_ns &&
        ui_now - g_notice_ns < 9000000000LL) {
        ImGui::Spacing();
        text_colored(kInfo, g_notice);
    }

    // Fase 2 preflight (read-only): a compact readiness line so the operator
    // knows whether START will actually take effect, before pressing it. It
    // reflects live truth only (no invented values, no gate duplication).
    {
        ImGui::Spacing();
        section_label("PREFLIGHT");
        const bool snap_ok = meta_fresh;
        const bool syms_ok = symbols_fresh;
        const bool ctrl_ok = can_control && !observer;
        ImGui::TextColored(
            ImGui::ColorConvertU32ToFloat4(snap_ok ? kPositive : kWarn),
            "engine snapshot %s", snap_ok ? "OK" : "MISSING");
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::TextColored(
            ImGui::ColorConvertU32ToFloat4(syms_ok ? kPositive : kWarn),
            "symbol catalogue %s", syms_ok ? "OK" : "MISSING");
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::TextColored(
            ImGui::ColorConvertU32ToFloat4(ctrl_ok ? kPositive : kWarn),
            "control %s", ctrl_ok ? "OK" : "READ-ONLY");
        ImGui::TextColored(
            ImGui::ColorConvertU32ToFloat4(
                (snap_ok && syms_ok && ctrl_ok) ? kPositive : kWarn),
            (snap_ok && syms_ok && ctrl_ok)
                ? "READY - one symbol per leg; START applies on the next launch."
                : "START may be a no-op until MISSING items are resolved "
                  "(start the engine / fix feed & catalogue).");
    }

    ImGui::Spacing();
    if (ImGui::BeginTabBar("strategy_tabs",
                           ImGuiTabBarFlags_FittingPolicyScroll)) {
        static bool strategy_tab_synced = false;
        ImGuiTabItemFlags one_flags = 0;
        ImGuiTabItemFlags two_flags = 0;
        if (!strategy_tab_synced) {
            if (prefs.strategy == 0)
                one_flags = ImGuiTabItemFlags_SetSelected;
            else
                two_flags = ImGuiTabItemFlags_SetSelected;
            strategy_tab_synced = true;
        }
        if (ImGui::BeginTabItem("OneLeg", nullptr, one_flags)) {
            if (prefs.strategy != 0) {
                prefs.strategy = 0;
                prefs.dirty = true;
            }
            draw_strategy_panel(snapshot, meta, symbols, symbols_fresh, live,
                                meta_fresh, has_meta, observer, can_control,
                                controls, static_cast<Nanos>(ui_now), prefs);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("TwoLeg", nullptr, two_flags)) {
            if (prefs.strategy != 1) {
                prefs.strategy = 1;
                prefs.dirty = true;
            }
            draw_strategy_panel(snapshot, meta, symbols, symbols_fresh, live,
                                meta_fresh, has_meta, observer, can_control,
                                controls, static_cast<Nanos>(ui_now), prefs);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

void close_engine_child() {
    poll_child();
    if (g_child.process != nullptr) {
        CloseHandle(g_child.process);
        g_child.process = nullptr;
    }
    g_child.running = false;
}

} // namespace hft::ui
