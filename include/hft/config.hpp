#pragma once
// Flat-JSON config loader (zero external dependencies).
// Supports one flat object: "key": value with string / number values.
// Arrays and nesting are intentionally out of scope for the MVP.
#include "hft/trading_schedule.hpp"
#include "risk.hpp" // RiskLimits

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hft {

// S22: one named entry-gate profile. Processor tabs link to "global" or to a
// declared profile through InstancePreset::scheduler.
struct ScheduleProfileConfig {
    std::string    name;
    ScheduleConfig schedule;
};

struct AppConfig {
    // Runtime mode: "replay" (deterministic, offline) or "udp" (live feed).
    std::string mode = "replay";

    std::uint32_t fast_venue_id    = 1;
    std::string   fast_venue_name  = "FastFeed";
    std::string   fast_replay_path;        // replay mode
    std::uint16_t fast_udp_port    = 20001; // udp mode
    std::string   fast_udp_group;           // optional multicast group
    // S16 OneLegMulti: extra FAST providers whose latest tick may reference
    // the momentum gap. CSV venue ids; the primary fast_venue_id is always
    // included. signal_venues are reference-only providers (SIGNAL role):
    // they feed the same best-tick reference but never execute. Ids >= 4 map
    // to extra_feed_ports (venue 4+i); those feeds start even without an
    // extra_ea_ports executor because they are reference-only.
    std::string   fast_venues;
    std::string   signal_venues;
    // S2: explicit provider roster. CSV of ROLE:VENUE entries, role one of
    // FAST|SIGNAL|SLOW|BACKTEST. Empty = derive roles from the legacy venue
    // keys above/below. Per-provider metadata uses keys of the form
    // "provider.<venue>.name|connector|symbol_map|exec_policy|symbols".
    // Credentials and passwords never belong in this section.
    std::string   providers;
    // S3: strategy instance / tab runtime. One engine tab == one .preset file
    // under preset_dir. Files are portable flat JSON and never contain
    // credentials. Base tabs keep their config endpoints; presets carry their
    // lifecycle state and any cloned tab's full parameters.
    std::string   preset_dir = "state/presets";
    bool          preset_autoload = true;
    bool          preset_autosave = true;
    bool          leadlag_persistence_enabled = false;
    int           max_instances   = 8; // includes config-built base tabs
    int           dpdk_port        = 0;     // dpdk mode: NIC port id (Linux only)
    std::string   dpdk_eal_args;           // overrides HFT_DPDK_EAL_ARGS


    std::uint32_t slow_venue_id    = 2;
    std::string   slow_venue_name  = "SlowBroker";
    std::string   slow_replay_path;
    std::uint16_t slow_udp_port    = 20002;
    std::string   slow_udp_group;           // optional multicast group
    std::uint16_t slow_tcp_port    = 20003; // TcpSource for the MT5 EA feeder
    std::uint16_t ea_port          = 21003; // EaOrderVenue for the MT5 EA executor (order_venue "ea")

    // TwoLeg second MT5 broker (venue 3): feeder + executor pair. Venue 2 is
    // broker A (slow_tcp_port/ea_port), venue 3 broker B.
    std::uint32_t legb_venue_id    = 3;
    std::string   legb_venue_name  = "BrokerB"; // trace/report label for venue 3
    std::uint16_t legb_tcp_port    = 20004; // TcpSource feeder for broker B
    std::uint16_t ea_port_b        = 21004; // EaOrderVenue executor for broker B

    // hftfeed.com FIX 4.4 fast feed (Top of Book L1, plain TCP).
    // TRIAL POSTPONED (ditunda) by the user — mode kept for later activation.
    // Password is NOT stored here — read the HFTFEED_PASSWORD environment
    // variable at runtime so no secrets land in config files.
    std::string   hftfeed_host           = "fix-server.hftfeed.com";
    std::uint16_t hftfeed_port           = 9030;
    std::string   hftfeed_sender_comp_id = "CLIENT1"; // assigned by the hftfeed portal
    std::string   hftfeed_username;                   // portal e-mail (tag 553)
    std::string   hftfeed_symbol_key   = "1013";      // EURUSD numeric key (tag 55)
    // R-08: FIX gap timeout before dropping depth and re-subscribing (ms).
    int           fix_gap_timeout_ms   = 2000;
    // runtime-only password (from Connections window DPAPI store or env
    // HFTFEED_PASSWORD) — never persisted in repo config files
    std::string   hftfeed_password;
    std::string   cfix_password;                      // same policy (CFIXAPI_PASSWORD)

    // cTrader Open API (Spotware) connector — 2-leg slow leg / execution.
    // Protobuf requires TLS port 5035. Secrets via env vars CTRADER_CLIENT_SECRET
    // and CTRADER_ACCESS_TOKEN (never stored in config files).
    std::string   ctrader_host        = "demo.ctraderapi.com";
    std::uint16_t ctrader_port        = 5035;
    std::string   ctrader_client_id;                  // openapi.ctrader.com app id
    std::string   ctrader_account_id;                 // ctidTraderAccountId (decimal)
    std::string   ctrader_symbol_id   = "1";          // EURUSD on most servers

    // cTrader FIX API (cFixApi) — quote + trade connections. Plain TCP by
    // default; S24 <venue>_ssl switches a session to implicit TLS.
    // Password via env CFIXAPI_PASSWORD (never stored in config files).
    std::string   cfix_host           = "demo.cfixapi.com";
    std::uint16_t cfix_quote_port     = 5201;
    std::uint16_t cfix_trade_port     = 5202;
    std::string   cfix_sender_comp_id = "demo.icmarkets.10139618";
    std::string   cfix_target_comp_id = "cServer";
    std::string   cfix_sender_sub_id = "QUOTE";
    std::string   cfix_username       = "10139618";
    std::string   cfix_symbol         = "1";    // EURUSD numeric id on demo

    // S24: TLS transport per FIX session (implicit TLS — wrap TCP directly).
    // The vendored mbedTLS 3 backend only negotiates TLS 1.2, so the TLS11/
    // TLS/SSL3 values are parsed but rejected with a clear runtime error
    // instead of silently downgrading. FIX logs are one pair of files per
    // session (<dir>/<session>.messages.current.log / .event.current.log)
    // with tags 554 and 925 redacted; enable with fix_log_enabled.
    bool          cfix_quote_ssl      = false;
    std::string   cfix_quote_tls      = "TLS12"; // TLS12|TLS11|TLS|SSL3
    bool          cfix_trade_ssl      = false;
    std::string   cfix_trade_tls      = "TLS12";
    bool          hftfeed_ssl         = false;
    std::string   hftfeed_tls         = "TLS12";
    bool          orderfix_ssl        = false;
    std::string   orderfix_tls        = "TLS12";
    bool          fix_log_enabled     = false;
    std::string   fix_log_dir         = "state/fixlog";

    // Order execution venue: "stub" (default, offline synthetic fills) |
    // "ctrader" (market orders via the authenticated cTrader session) |
    // "fix" (FIX 4.4 35=D venue below; password via env FIXORDER_PASSWORD).
    std::string   order_venue         = "stub";

    // Multi-symbol: comma-separated TickData.symbol names, aligned by index
    // with the per-venue symbol lists (hftfeed_symbol_key, cfix_symbol).
    std::string   symbols             = "EURUSD";

    // Metrics (Prometheus pull): HTTP /metrics endpoint on metrics_port
    // (0 = disabled). Persist: binary tick log under ticks_dir.
    std::uint16_t metrics_port        = 0;
    bool          persist_ticks       = false;
    bool          persist_encrypt     = false; // TFWE (AES-CTR+HMAC) tick log
    std::string   ticks_key_path      = "state/ticks.key"; // DPAPI-wrapped key
    std::string   journal_orders_path = "state/orders.journal"; // order lifecycle
    std::string   heartbeat_path;      // e.g. "state/heartbeat" (empty = off)
    std::string   ticks_dir           = "ticks";

    // Strategy engine: global type ("momentum" | "meanrev"); per-symbol
    // overrides via "<SYMBOL>.strategy" config keys (resolved in main).
    std::string   strategy            = "momentum";
    std::string   raw;                             // loaded config text

    std::string   orderfix_host            = "";
    std::uint16_t orderfix_port            = 0;
    std::string   orderfix_sender_comp_id  = "";
    std::string   orderfix_username        = "";

    std::string symbol        = "EURUSD";
    double     point          = 0.00001;
    double     min_gap_points = 25.0;  // main.xml: MinimumLevel
    double     lot            = 0.01;  // main.xml: Lot
    double     tp_points      = 1.0;   // main.xml Close: FixTP
    double     sl_points      = 7.0;   // main.xml Close: FixSL

    int max_runtime_sec = 10; // safety stop for replay/udp; 0 = run until Ctrl-C
    int close_after_sec = 0;  // force exit N seconds after entry fill (0 = off;
                              // dedicated Open->Close connection test)
    bool cfix_discover = false; // subscribe every cfix_symbol id as "F<id>"
                                // (symbol-id discovery — find BTC by price)
    bool cfix_security_list = false; // request Security List (35=x/35=y) after logon
                                     // to get official id->name map from cTrader
    int  cfix_chunk    = 100;   // symbols per MarketDataRequest (cServer cap)
    int startup_cooldown_sec = 5; // entries gated until feeders+executors are
                                  // connected, then this cooldown elapses
    // Venue staleness watchdog: entries are gated unless BOTH venues ticked
    // within this window (seconds; 0 = disabled). Prevents trading on stale
    // feeds (plan Risk 2: market data gaps).
    double stale_limit_sec = 5.0;
    // WP7 cost model (Phase 0): gap formula and round-trip commission.
    // signal_mode 0 = mid/mid (default for OneLeg: robust to spread spikes,
    // execution still uses the slow venue's real bid/ask), 1 = tradable
    // (fast bid - slow ask). TwoLeg ignores this (always executable bid/ask).
    int    signal_mode       = 0;
    double commission_points = 0.0;
    // WP7 protective guards (own-trades mode). Disabled by default; the live
    // configs enable them per symbol.
    bool   exec_guard_enabled         = false;
    int    exec_guard_threshold_ms    = 1000;
    int    exec_guard_max_total       = 10;
    int    exec_guard_max_consecutive = 3;
    bool   slip_guard_enabled         = false;
    double slip_guard_points          = 150.0;
    int    slip_guard_max_total       = 10;
    int    slip_guard_max_consecutive = 3;
    // S7 Session Control (WP7): synthetic session equity in price points.
    // initial > 0 and pct > 0 enables the trailing drawdown gate; 0/0 = off.
    // The gate blocks NEW entries until restart; exits keep running.
    double session_initial_balance_pt = 0.0;
    double session_max_drawdown_pct   = 0.0;
    // S5 Execution Control external-provider probe. When enabled, a dedicated
    // EA listener receives a real Buy test trade every period; the slower of
    // open/close execution times is compared with exec_probe_threshold_ms.
    // Own-trades mode (exec_guard_enabled) and this mode are mutually exclusive.
    bool          exec_probe_enabled     = false;
    std::uint16_t exec_probe_port        = 0; // 0 = no listener
    std::string   exec_probe_symbol;          // empty = first cfg symbol
    double        exec_probe_lot         = 0.01;
    int           exec_probe_threshold_ms = 1500;
    double        exec_probe_period_sec  = 30.0;
    double        exec_probe_timeout_ms  = 5000.0;
    std::uint32_t exec_probe_magic       = 990099;
    // WP7 holding-time masking: MinOrderTime + Randomized Closure (seconds).
    double min_hold_sec           = 0.0;
    double random_close_from_sec = 0.0;
    double random_close_to_sec   = 0.0;
    // Entry order type: market (default) | limit | stop | postonly.
    // Non-market entries use signal reference +/- entry_limit_offset_points
    // (limit: better price; stop: breakout price). Watchdog cancels resting
    // orders that do not report in time.
    std::string entry_order_type = "market";
    double      entry_limit_offset_points = 0.0;
    // Risk suite (#14): 0 = disabled.
    double max_drawdown_pct = 0.0;   // equity drawdown circuit breaker
    double max_vol_points   = 0.0;   // realized-vol filter (window moves, pts)
    double max_notional     = 0.0;   // per-order notional cap (account ccy)

    // Smart order routing / extra venues (#5/#15)
    bool   sor_enabled = false;
    std::string sor_venues;                 // CSV venue ids eligible for SOR
    double sor_split_tolerance_points = 0.0; // 0 = no splitting
    double sor_latency_penalty_points = 0.0; // points per second of RTT
    std::string extra_ea_ports;    // CSV EA executor ports (venues 4,5,...)
    std::string extra_feed_ports;  // CSV feeder ports aligned with extra_ea_ports
    // Multi-account fan-out (#11): follower EA ports + lot multipliers (CSV)
    std::string fanout_ea_ports;
    std::string fanout_multipliers;
    // Compliance (#16): hash-chained audit CSV + retention + clock guard
    std::string compliance_path = "state/compliance/orders.csv";
    int         compliance_retention_days = 0; // 0 = keep forever
    // R-10: SOR venue scores persisted across restarts (JSON Lines).
    std::string venue_stats_path = "state/venue_stats.json";
    // R-06: append-only signed checkpoint ledger for the compliance chain.
    // Empty path = off. The private key path is env-only (HFT_ANCHOR_PRIVATE_KEY)
    // so no signing material path ever lives in a repo config.
    std::string compliance_anchor_path;
    std::string compliance_anchor_public_key;
    int         compliance_anchor_every = 100;
    // R-14: EA REPORT lines drained per second (0 = unlimited)
    int         report_rate_limit_per_sec = 200;
    double      max_clock_offset_ms = 0.0;     // 0 = clock guard off
    double      account_leverage = 0.0;        // 0 = margin check off
    double      max_margin = 0.0;              // account-ccy margin cap (0 = off)
    // S20: UTC entry schedule (working hours + manual news blackouts).
    // Exits are never gated. Disabled by default; invalid + enabled is fatal.
    ScheduleConfig schedule;
    // S22: on entering a closed/blackout window also flatten every open
    // position once (WP7 Scheduler "Close All"). Default keeps exits running
    // on their own and only blocks new entries.
    bool          schedule_close_all = false;
    // S22: named entry-gate profiles. schedule_profiles is a CSV of safe ids;
    // each schedule.<id>.* key uses the same semantics as the global
    // schedule_* keys. An empty or malformed list is fatal:
    // a tab must never fall through to "entries always open".
    std::vector<ScheduleProfileConfig> schedule_profiles;
    bool          schedule_profiles_valid = true;

    // S7: periodic EA position reconciliation (Session Control). Every
    // `emergency_reconciler_sec` the engine asks the terminal for its open
    // tickets, compares them with the report-driven book and, on a
    // mismatch, flattens all tickets on that symbol and gates new entries
    // for `emergency_resume_sec`. 0 = disabled.
    double        emergency_reconciler_sec = 5.0;
    double        emergency_resume_sec     = 60.0;
    // S10: Smart Close. If the adverse difference between the signal price
    // and the actual entry fill consumes `smart_close_slippage_pct` percent
    // of the entry edge (in points), the position is closed immediately
    // instead of waiting for TP/SL. With adjust_tpsl the surviving target is
    // measured from the fill so the slippage is not paid twice.
    bool          smart_close_enabled      = false;
    double        smart_close_slippage_pct = 80.0;
    bool          smart_close_adjust_tpsl  = true;

    // A1: a stop-loss must never be held by MinOrderTime / randomized-closure
    // (that gate is a hold-time policy for take-profits and gap closes). When
    // true (default) an SL hit exits immediately even inside min_hold_sec;
    // when false the legacy behaviour (SL also waits) is restored.
    bool          protect_sl_from_hold     = true;

    // A2: when true, a TP / combined-gap / at_mean close is held while a leg's
    // spread exceeds its exit cap (max/exits spread points). Stop-losses are
    // never gated. Default off keeps legacy behaviour; one-leg momentum keeps
    // its existing exit-spread behaviour independent of this flag.
    bool          use_exit_spread_gate     = false;

    // A3: TP/SL anchor. "entry" (default) measures the bracket from the actual
    // fill; "signal" measures from the strategy's reference price so slippage
    // does not shift the target. "signal" requires the position journal so it
    // can be restored after a restart (validated at startup).
    std::string   tp_sl_anchor             = "entry";

    // A4: active gap-convergence exit. When use_close_gap is on and the open
    // position's favourable move reaches close_gap_points (after an optional
    // start delay), the engine closes as a take-profit. It follows the hold
    // policy and never blocks a stop-loss. close_gap_points 0 = off.
    bool          use_close_gap            = false;
    double        close_gap_points         = 0.0;
    int           close_gap_start_delay_ms = 0;

    // S8: broker-side Real TP/SL for single-leg entries (TwoLeg pairs keep
    // their combined market exit so one leg can never close alone). The
    // initial bracket is fill +/- (tp_points|sl_points + pad). Breakeven moves
    // SL to the fill after `breakeven_points` of profit; trailing keeps SL
    // `trailing_points` behind the best price and only moves it by at least
    // `trailing_step_points`. Updates are throttled by protect_throttle_ms.
    bool          broker_tp_sl_enabled    = false;
    double        broker_tp_pad_points    = 0.0;
    double        broker_sl_pad_points    = 0.0;
    double        breakeven_points        = 0.0;
    double        trailing_points         = 0.0;
    double        trailing_step_points    = 1.0;
    int           protect_throttle_ms     = 250;

    // S12: volume management. `lot` above is the fixed-mode size.
    // risk_pct > 0 sizes from equity and SL distance; equity_divider > 0
    // sizes equity/divider; both 0 keeps the fixed lot. `account_equity` is
    // the reference balance at startup (engine equity adds session P&L).
    // volume_min/max/step map the WP7 MinVolume/MaxVolume/VolumeStep and
    // MinLot/LotStep names. They are the FALLBACK: on attach the MT5 EA
    // reports its real SYMBOL_VOLUME_MIN/MAX/STEP (S12 SPEC) and the engine
    // uses those values for sizing and order validation instead. ntrades =
    // parallel child orders per signal (single-leg entries; a hedge pair
    // stays 1).
    double        volume_risk_pct      = 0.0;
    double        volume_equity_divider = 0.0;
    double        account_equity       = 0.0;
    double        volume_min_lots      = 0.01;
    double        volume_max_lots      = 100.0;
    double        volume_step_lots     = 0.01;
    int           ntrades              = 1;

    // S20: provider trace. `trace_dir` receives the settings XML, one binary
    // <provider>.ticks file per venue, and the Trades Discovery / Feed Speed
    // Compare summaries. qu_/db_ CSV streams are opt-in (they are written per
    // update/fill, the binary tick trace is the normal recording mode).
    bool          trace_enabled        = false;
    bool          trace_quotes_csv     = false;
    std::string   trace_dir            = "state/trace";
    double        trace_feed_window_ms = 250.0;
    // #7: use depth microprice (FIX L2) instead of plain mid in strategies
    bool        use_microprice = false;
    // #13 execution algos: "" | "twap" | "vwap" (child-order slicing)
    std::string algo_execution;
    int         algo_slices = 4;
    int         algo_interval_ms = 2000;
    int         algo_min_qty_micro = 2; // only slice when qty >= this
};

// loaded (optional, may be null) is set true only when the file was
// read and non-empty. Callers given an explicit path can use it to fail fast
// instead of silently trading on defaults.
AppConfig load_app_config(const std::string& path, bool* loaded = nullptr);
RiskLimits load_risk_limits(const std::string& path, bool* loaded = nullptr);
RiskLimits load_risk_limits(const std::string& path,
                            const std::vector<std::string>& symbols,
                            bool* loaded = nullptr);
bool apply_risk_guard_file(const std::string& path,
                           const std::vector<std::string>& symbols,
                           RiskLimits& limits, std::size_t* applied,
                           std::string* error);

// Lint the top-level JSON keys of a config against the central registry
// (hft/config_schema.hpp): returns the keys that are neither a known top-level
// key, a known "<SYM>.<suffix>", nor under an allowed structured prefix.
// Used by --check-config to surface typos / drift without rejecting the config.
std::vector<std::string> lint_unknown_config_keys(const std::string& raw,
                                                 const std::vector<std::string>& symbols);

// Per-symbol overrides: config keys of the form "<SYMBOL>.<field>" (e.g.
// "GBPUSD.min_gap_points": 40, "USDJPY.strategy": "meanrev") override the
// global defaults per symbol. Resolved after load via AppConfig::lookup.
struct AppConfig;
double lookup_num(const std::string& cfg_text, const std::string& key, double def);
std::string lookup_str(const std::string& cfg_text, const std::string& key,
                       const std::string& def);

// Split a comma-separated config list ("A,B,C") into trimmed items.
inline std::vector<std::string> split_list(const std::string& csv) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= csv.size()) {
        const std::size_t comma = csv.find(',', start);
        std::string item = csv.substr(start, comma == std::string::npos
                                                 ? std::string::npos
                                                 : comma - start);
        // trim
        const auto not_space = [](char c) { return c != ' ' && c != '\t'; };
        std::size_t b = 0;
        while (b < item.size() && !not_space(item[b])) ++b;
        std::size_t e = item.size();
        while (e > b && !not_space(item[e - 1])) --e;
        if (e > b) out.push_back(item.substr(b, e - b));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

// Wire symbol = the broker/terminal-native name of an instrument. A strategy
// trades one canonical config symbol, but each venue may quote it under a
// different name (e.g. "GOLD" vs "XAUUSDs"); the EA bridge carries the venue
// name end to end. OrderRequest/TickData store the symbol in a char[12], so a
// wire symbol is 1..11 printable chars from [A-Za-z0-9._#-].
inline bool valid_wire_symbol(std::string_view symbol) {
    if (symbol.empty() || symbol.size() > 11) return false;
    for (const char c : symbol) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                        c == '#' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Broker names append a suffix to the base symbol ("EURUSD.m", "EURUSD.ecn",
// "XAUUSDs"). This decides whether `candidate` is a broker variant of the
// canonical `base`, so the UI can auto-pick the wire name without guessing.
// The rule is deliberately conservative to avoid cross-pair matches:
//   - exact equal                       -> true
//   - "base" + separator + <=8 suffix   -> true   (".m", ".ecn", "+", "_#")
//   - "base" + 1..3 ASCII letters       -> true   ("s" in "XAUUSDs")
//   - anything else (e.g. "EURUSDJPY")  -> false
// `extra` is an optional comma list of curated suffixes ("m,ecn,pro") that are
// accepted even when they carry no separator (matched case-insensitively).
inline bool symbol_variant_of(std::string_view base,
                              std::string_view candidate,
                              std::string_view extra_suffixes = {}) {
    if (base.empty() || candidate.empty()) return false;
    if (base == candidate) return true;
    if (candidate.size() <= base.size()) return false;
    if (candidate.compare(0, base.size(), base) != 0) return false;
    const std::string_view rem = candidate.substr(base.size());

    // Curated suffixes (no separator): "EURUSD" + "pro".
    std::size_t start = 0;
    while (start <= extra_suffixes.size()) {
        std::size_t comma = extra_suffixes.find(',', start);
        if (comma == std::string_view::npos) comma = extra_suffixes.size();
        std::string_view tok = extra_suffixes.substr(start, comma - start);
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t'))
            tok.remove_prefix(1);
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t'))
            tok.remove_suffix(1);
        if (!tok.empty() && tok.size() == rem.size()) {
            bool same = true;
            for (std::size_t i = 0; i < tok.size(); ++i) {
                char a = rem[i];
                char b = tok[i];
                if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
                if (a != b) { same = false; break; }
            }
            if (same) return true;
        }
        if (comma == extra_suffixes.size()) break;
        start = comma + 1;
    }

    // Separator form: ".m", ".ecn", "+", "_s", "-x", "#p".
    const char first = rem.front();
    if (first == '.' || first == '+' || first == '_' || first == '-' ||
        first == '#') {
        // Bare "+" is a real cTrader suffix ("EURUSD+").
        if (rem.size() == 1) return first == '+';
        if (rem.size() > 9) return false;  // sep + <=8 chars
        for (std::size_t i = 1; i < rem.size(); ++i) {
            const char c = rem[i];
            const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '#';
            if (!ok) return false;
        }
        return true;
    }

    // Bare alphabetic suffix. Only 1..2 chars, and a 1-char suffix must be
    // lowercase ("XAUUSDs"). A 3-letter all-caps tail is a currency code, i.e.
    // a different pair ("EURUSD" + "JPY"), so it is rejected, not a suffix.
    if (rem.size() >= 1 && rem.size() <= 2) {
        for (const char c : rem)
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')))
                return false;
        if (rem.size() == 1 && rem.front() >= 'A' && rem.front() <= 'Z')
            return false;
        return true;
    }
    return false;
}

// Resolve a symbol's price increment in 1e-8 fixed point. "<SYM>.point"
// overrides the global default; a non-positive / non-finite value is rejected
// (returns 0). This is the single source of truth for per-symbol scaling:
// EURUSD 0.00001 (5dp) and XAUUSD 0.01 (2dp) must never share one scalar or
// spread/gap/TP-SL/PnL are off by 10x-1000x.
inline std::int64_t resolve_symbol_point_px(double point) {
    if (!(point > 0.0) || point > 1.0) return 0;  // also rejects NaN
    const double px = point * 1e8;
    if (!(px >= 1.0) || px > 1e8) return 0;
    return static_cast<std::int64_t>(px + 0.5);
}

// Price display digits for an increment (0.00001 -> 5, 0.01 -> 2).
inline int point_px_digits(std::int64_t point_px) {
    if (point_px <= 0) return 0;
    double step = static_cast<double>(point_px) / 1e8;
    int d = 0;
    while (step < 0.999 && d < 8) {
        step *= 10.0;
        ++d;
    }
    return d;
}

// Pick one canonical symbol out of the config `symbols` list. An empty `want`
// selects the first entry; a non-empty `want` must match exactly (fail-closed,
// no case folding: config keys are raw substrings). On failure `error` receives
// the configured alternatives so the caller can print them.
inline bool select_config_symbol(const std::vector<std::string>& symbols,
                                 const std::string& want, std::size_t* index,
                                 std::string* error) {
    if (symbols.empty()) {
        if (error != nullptr) *error = "config has no symbols";
        return false;
    }
    if (want.empty()) {
        if (index != nullptr) *index = 0;
        return true;
    }
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        if (symbols[i] == want) {
            if (index != nullptr) *index = i;
            return true;
        }
    }
    if (error != nullptr) {
        std::string joined;
        for (const auto& s : symbols) {
            if (!joined.empty()) joined += ", ";
            joined += s;
        }
        *error = "symbol '" + want + "' not in config symbols (" + joined + ")";
    }
    return false;
}

// MP-03 / fail-closed: a LIVE EA venue must carry EA_AUTH_TOKEN unless the
// operator explicitly opts out with EA_ALLOW_NO_AUTH=1. "LIVE" is the same
// definition the engine uses at startup: cfix/twoleg/hftfeed with a host that
// is not clearly a demo host. Single source of truth so the UI's pre-START
// check and the engine's startup guard cannot drift apart.
inline bool ea_live_auth_missing(const std::string& mode,
                                 const std::string& host,
                                 const std::string& order_venue,
                                 bool token_present,
                                 bool allow_no_auth) {
    if (order_venue != "ea") return false;
    if (token_present) return false;
    if (allow_no_auth) return false;
    if (mode != "cfix" && mode != "twoleg" && mode != "hftfeed")
        return false;
    return host.find("demo") == std::string::npos &&
           host.find("Demo") == std::string::npos;
}

} // namespace hft
