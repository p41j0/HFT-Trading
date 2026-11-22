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
#include "hft/ea_executor.hpp"
#include "hft/ctrader_session.hpp"
#include "hft/execution.hpp"
#include "hft/fix_order_session.hpp"
#include "hft/fix_session.hpp"
#include "hft/market_data.hpp"
#include "hft/metrics.hpp"
#include "hft/tick_writer.hpp"
#include "hft/position.hpp"
#include "hft/risk.hpp"
#include "hft/scheduler.hpp"
#include "hft/strategy.hpp"
#include "hft/truefx_source.hpp"
#include "hft/ml_strategy.hpp"
#include "hft/online_learner.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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
    std::string  group;
    std::string  stg_type;
    std::string  exit_mode = "tpsl";
    bool         hedge_mirror = false; // twoleg: mirror opposite leg on sibling venue
    std::size_t  slot   = 0;
    std::uint32_t trade_venue = 0;               // executor venue this engine trades on
    std::vector<std::uint32_t> fresh_venues;     // per-engine staleness gate
    std::unique_ptr<IStrategy> strat;
    PositionKeeper keeper;
    RiskManager    risk;
    std::int64_t   exit_dev = 5;
    std::uint64_t entry_order_id   = 0;
    std::uint64_t open_position_id = 0;
    Nanos         entry_filled_ns  = 0; // close_after_sec timing anchor
    std::uint64_t closes           = 0;
    std::uint64_t orders_sent      = 0;
    std::int64_t  combined_target  = 30;   // gap-narrowing take-profit, points
    std::int64_t  combined_stop    = 3000; // gap-widening stop, points
    SymbolEngine(const RiskLimits& limits, double contract_size)
        : keeper(contract_size), risk(limits) {}
};

// Executor facade for per-venue order routing (TwoLeg): send_order dispatches
// by the order's venue_id (fallback = the single default venue), poll_report
// drains every member executor in turn. Single-venue setups are unaffected:
// with one member it behaves exactly like the venue itself.
class MultiVenueExecutor final : public IOrderVenue {
public:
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

    std::optional<ExecutionReport> poll_report() override {
        for (IOrderVenue* m : members_) {
            if (auto r = m->poll_report()) return r;
        }
        return std::nullopt;
    }

    void set_route(std::uint32_t venue_id, IOrderVenue* v) {
        by_venue_[venue_id] = v;
    }

private:
    std::unordered_map<std::uint32_t, IOrderVenue*> by_venue_;
    IOrderVenue*                    fallback_ = nullptr;
    std::vector<IOrderVenue*>       members_;
};

} // namespace

int main(int argc, char** argv) {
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

    std::string cfg_path = argc > 1 ? argv[1] : find_config_dir() + "/mvp_config.json";
    std::string cfg_dir  = [&]() {
        const auto slash = cfg_path.find_last_of("/\\");
        return slash == std::string::npos ? "config" : cfg_path.substr(0, slash);
    }();
    {
        const auto slash = cfg_path.find_last_of("/\\");
        if (slash != std::string::npos) cfg_dir = cfg_path.substr(0, slash);
    }
    const std::string risk_path = cfg_dir + "/risk_limits.json";
    const AppConfig   cfg       = load_app_config(cfg_path);
    const RiskLimits  limits    = load_risk_limits(risk_path);

    const auto symbol_names = split_list(cfg.symbols);
    const auto hftfeed_keys = split_list(cfg.hftfeed_symbol_key);
    const auto cfix_ids     = split_list(cfg.cfix_symbol);
    const auto truefx_pairs = split_list(cfg.truefx_pair);
    if (symbol_names.empty()) {
        std::printf("error: config 'symbols' list is empty\n");
        return 1;
    }

    setvbuf(stdout, nullptr, _IONBF, 0);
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
        tick_writer = std::make_unique<TickWriter>(cfg.ticks_dir);
        if (tick_writer->ok())
            std::printf("tick log: %s\n", tick_writer->path().c_str());
        else
            std::printf("tick log: FAILED to open %s\n",
                        tick_writer->path().c_str());
    }
    MetricsSnap metrics_snap;

    std::vector<std::unique_ptr<SymbolEngine>> engines;
    StrategyScheduler scheduler;
    std::size_t slot_i = 0;
    for (std::size_t i = 0; i < symbol_names.size(); ++i) {
        const std::string& nm = symbol_names[i];
        const std::string engines_list =
            lookup_str(cfg.raw, nm + ".engines", cfg.strategy);
        std::printf("DEBUG: symbol=%s engines_list='%s' default='%s' cfg.mode='%s'\n",
                    nm.c_str(), engines_list.c_str(), cfg.strategy.c_str(),
                    cfg.mode.c_str());
        std::uint8_t group_idx = 0;
        for (const auto& stype : split_list(engines_list)) {
            const std::string pf(nm + ".");
            const std::int64_t gap_i = static_cast<std::int64_t>(std::llround(
                lookup_num(cfg.raw, pf + "min_gap_points", cfg.min_gap_points)));
            const std::int64_t spread_i = static_cast<std::int64_t>(std::llround(
                lookup_num(cfg.raw, pf + "max_spread_points", limits.max_spread_points)));
            const Lots lot_i = static_cast<Lots>(std::llround(
                lookup_num(cfg.raw, pf + "lot", cfg.lot) * LOT_SCALE));
            // Contract size per symbol for exact P&L (EURUSD 100000, crypto 1
            // unit per lot); default keeps the EURUSD behaviour.
            const double contract_i =
                lookup_num(cfg.raw, pf + "contract_size", 100000.0);
            auto e = std::make_unique<SymbolEngine>(limits, contract_i);
            e->symbol   = nm;
            e->group    = std::string(1, 'A' + group_idx);
            e->name     = nm + "/" + e->group;
            e->slot     = slot_i++;
            e->stg_type = stype;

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

            if (stype == "ml_alpha") {
                const std::string model_path = lookup_str(
                    cfg.raw, pf + "ml_model", "models/eurusd_linear.json");
                const MlModel model = MlModel::load_file(model_path);
                const std::int64_t win_i = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "window", 32)));
                e->strat = std::make_unique<MlAlphaStrategy>(
                    cfg.slow_venue_id, nm.c_str(), point_px, model, lot_i,
                    static_cast<std::size_t>(win_i > 0 ? win_i : 32));
                std::printf("strategy [%s] ml_alpha win=%lld lot=%s model=%s\n",
                            e->name.c_str(), static_cast<long long>(win_i),
                            lots_to_string(lot_i).c_str(), model_path.c_str());
            } else if (stype == "twoleg") {
                // Cross-broker spread between MT5 leg A (venue 2) and leg B
                // (venue 3); the engine only executes the side matching its
                // trade_venue (set via engine_venues).
                e->strat = std::make_unique<TwoLegSpreadStrategy>(
                    cfg.slow_venue_id, cfg.legb_venue_id, nm.c_str(), point_px,
                    gap_i, spread_i, lot_i);
                e->exit_mode = lookup_str(cfg.raw, pf + "exit_mode",
                                          "combined_gap");
                e->combined_target = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "combined_target_points", 30.0)));
                e->combined_stop = static_cast<std::int64_t>(std::llround(
                    lookup_num(cfg.raw, pf + "combined_stop_points", 3000.0)));
                std::printf("strategy [%s] twoleg v%u<->v%u gap=%lld spread=%lld lot=%s trade=v%u exit=%s target=%lld stop=%lld\n",
                            e->name.c_str(), cfg.slow_venue_id,
                            cfg.legb_venue_id, static_cast<long long>(gap_i),
                            static_cast<long long>(spread_i),
                            lots_to_string(lot_i).c_str(), venue_i,
                            e->exit_mode.c_str(),
                            static_cast<long long>(e->combined_target),
                            static_cast<long long>(e->combined_stop));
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
                    cfg.slow_venue_id, nm.c_str(), point_px, dev_i, lot_i,
                    static_cast<std::size_t>(win_i > 0 ? win_i : 20));
                std::printf("strategy [%s] meanrev dev=%lld win=%lld lot=%s exit_dev=%lld\n",
                            e->name.c_str(), static_cast<long long>(dev_i),
                            static_cast<long long>(win_i),
                            lots_to_string(lot_i).c_str(),
                            static_cast<long long>(e->exit_dev));
            } else {
                e->strat = std::make_unique<MomentumArbitrageStrategy>(
                    cfg.fast_venue_id, cfg.slow_venue_id, nm.c_str(), point_px,
                    gap_i, spread_i, lot_i);
                std::printf("strategy [%s] momentum gap=%lld spread=%lld lot=%s\n",
                            e->name.c_str(), static_cast<long long>(gap_i),
                            static_cast<long long>(spread_i),
                            lots_to_string(lot_i).c_str());
            }
            e->hedge_mirror =
                lookup_num(cfg.raw, pf + "hedge_mirror", 0.0) != 0.0;

            // Venue assignment + per-engine freshness set (staleness gate
            // checks these venues instead of the global fast/slow pair).
            e->trade_venue = venue_i;
            if (stype == "twoleg") {
                e->fresh_venues = {cfg.slow_venue_id, cfg.legb_venue_id};
            } else if (stype == "momentum") {
                e->fresh_venues = {cfg.fast_venue_id, cfg.slow_venue_id};
            } else {
                e->fresh_venues = {venue_i != 0 ? venue_i : cfg.slow_venue_id};
            }
            scheduler.add(nm, e->strat.get(), 0);
            metrics_snap.sym_active[e->slot].store(1, std::memory_order_relaxed);
            engines.push_back(std::move(e));
            ++group_idx;
        }
    }
    // Tick path: route_all hands back strategy pointers — map each strategy
    // to its owning engine (keying by NAME here broke A/B routing: names are
    // "EURUSD/A" while the lookup used symbol_name() == "EURUSD", so every
    // tick silently skipped the strategy).
    std::unordered_map<IStrategy*, SymbolEngine*> engine_by_strat;
    for (auto& e : engines) engine_by_strat[e->strat.get()] = e.get();

    std::unique_ptr<MetricsServer> metrics_server;
    if (cfg.metrics_port > 0) {
        std::vector<std::string> mnames;
        for (const auto& e : engines) mnames.push_back(e->name);
        metrics_server = std::make_unique<MetricsServer>(
            metrics_snap, "0.0.0.0", cfg.metrics_port, mnames.data(),
            mnames.size());
        std::printf("metrics : http://localhost:%u/metrics\n",
                    static_cast<unsigned>(cfg.metrics_port));
    }

    // Track predicted returns for ML engines (for online learning feedback)
    std::unordered_map<std::uint64_t, double> entry_predictions;     // order_id -> predicted return score
    std::unordered_map<std::uint64_t, double> entry_pnls;            // position_id -> PnL at entry (for delta calc)
    std::map<std::string, double> engine_pnl_history;      // engine name -> running PnL for promotion
    std::map<std::string, double> engine_win_rate;         // engine name -> win rate approximation
    std::unordered_map<std::string, double> engine_entry_pnls;       // engine name -> PnL at last entry

    // Online learning components (ML weight updates, A/B promotion, checkpointing)
    OnlineLearner online_learner(1e-5, 1e-4);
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
    std::unique_ptr<CTraderSpotSession>   ctrader_session;
    std::unique_ptr<FixMarketDataSession> cfix_quote_session;

    const auto add_hftfeed_fast = [&]() {
        FixSessionConfig sc;
        sc.host           = cfg.hftfeed_host;
        sc.port           = cfg.hftfeed_port;
        sc.sender_comp_id = cfg.hftfeed_sender_comp_id;
        sc.username       = cfg.hftfeed_username;
        if (const char* pw = std::getenv("HFTFEED_PASSWORD")) sc.password = pw;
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
        sc.sender_comp_id  = cfg.cfix_sender_comp_id;
        sc.target_comp_id  = cfg.cfix_target_comp_id;
        sc.target_sub_id   = "QUOTE";
        sc.sender_sub_id   = "QUOTE";
        sc.username        = cfg.cfix_username;
        sc.md_update_type_incremental = true;
        if (const char* pw = std::getenv("CFIXAPI_PASSWORD")) sc.password = pw;
        for (std::size_t i = 0; i < symbol_names.size(); ++i)
            sc.symbols.emplace_back(
                i < cfix_ids.size() ? cfix_ids[i] : cfix_ids.back(),
                symbol_names[i]);
        cfix_quote_session = std::make_unique<FixMarketDataSession>(sc, venue_id);
        sources.push_back(std::make_unique<SessionView>(cfix_quote_session.get()));
    };

    if (cfg.mode == "hftfeed") {
        add_hftfeed_fast();
        sources.push_back(std::make_unique<TcpSource>(cfg.slow_tcp_port, cfg.slow_venue_id));
        std::printf("hftfeed: %s:%u (fast, %zu symbols) + tcp :%u (slow, MT5 EA)\n",
                    cfg.hftfeed_host.c_str(), static_cast<unsigned>(cfg.hftfeed_port),
                    symbol_names.size(), static_cast<unsigned>(cfg.slow_tcp_port));
    } else if (cfg.mode == "cfix" || cfg.mode == "cfix-demo") {
        if (cfg.mode == "cfix") {
            add_cfix_quote(cfg.fast_venue_id);
            sources.push_back(std::make_unique<TcpSource>(cfg.slow_tcp_port,
                                                          cfg.slow_venue_id));
            std::printf("cfix mode: %s:%u (fast) + tcp :%u (slow, MT5 EA)\n",
                        cfg.cfix_host.c_str(), static_cast<unsigned>(cfg.cfix_quote_port),
                        static_cast<unsigned>(cfg.slow_tcp_port));
        } else {
            sources.push_back(std::make_unique<ReplaySource>(cfg.fast_replay_path,
                                                             cfg.fast_venue_id));
            add_cfix_quote(cfg.slow_venue_id);
            std::printf("cfix-demo mode: replay (fast) + %s:%u (slow, cFIX quote)\n",
                        cfg.cfix_host.c_str(), static_cast<unsigned>(cfg.cfix_quote_port));
        }
    } else if (cfg.mode == "truefx" || cfg.mode == "truefx-demo") {
        TrueFxConfig tc;
        tc.host        = cfg.truefx_host;
        tc.port        = cfg.truefx_port;
        tc.user        = cfg.truefx_user;
        tc.poll_interval_ms = cfg.truefx_poll_ms;
        tc.quality     = cfg.truefx_quality;
        if (const char* pw = std::getenv("TRUEFX_PASSWORD")) tc.password = pw;
        for (std::size_t i = 0; i < symbol_names.size(); ++i)
            tc.pairs.emplace_back(
                i < truefx_pairs.size() ? truefx_pairs[i] : truefx_pairs.back(),
                symbol_names[i]);
        sources.push_back(std::make_unique<TrueFxSource>(tc, cfg.fast_venue_id));
        if (cfg.mode == "truefx") {
            sources.push_back(std::make_unique<TcpSource>(cfg.slow_tcp_port,
                                                          cfg.slow_venue_id));
            std::printf("truefx mode: %zu pairs (fast) + tcp :%u (slow, MT5 EA)\n",
                        symbol_names.size(), static_cast<unsigned>(cfg.slow_tcp_port));
        } else {
            add_cfix_quote(cfg.slow_venue_id);
            std::printf("truefx-demo mode: TrueFX %zu pairs (fast) + cFIX quote (slow)\n",
                        symbol_names.size());
        }
    } else if (cfg.mode == "udp") {
        sources.push_back(std::make_unique<UdpSource>(cfg.fast_udp_port, cfg.fast_venue_id));
        sources.push_back(std::make_unique<UdpSource>(cfg.slow_udp_port, cfg.slow_venue_id));
        std::printf("listening: udp :%u (fast) :%u (slow)\n",
                    static_cast<unsigned>(cfg.fast_udp_port),
                    static_cast<unsigned>(cfg.slow_udp_port));
    } else if (cfg.mode == "dpdk") {
        // Linux DPDK fast leg (stub builds degrade to an empty source).
        // Extra EAL args (vdevs, PCI allow-list, --no-huge) via the
        // HFT_DPDK_EAL_ARGS environment variable — host-specific.
        sources.push_back(
            std::make_unique<DpdkSource>(cfg.dpdk_port, cfg.fast_venue_id));
        sources.push_back(std::make_unique<TcpSource>(cfg.slow_tcp_port,
                                                      cfg.slow_venue_id));
        std::printf("dpdk mode: port %d (fast, zero-copy) + tcp :%u (slow, MT5 EA)\n",
                    cfg.dpdk_port, static_cast<unsigned>(cfg.slow_tcp_port));
    } else if (cfg.mode == "twoleg") {
        // Two MT5 broker legs: venue 2 = broker A feeder, venue 3 = broker B
        // feeder; executors (order_venue "ea") pair per venue below.
        sources.push_back(std::make_unique<TcpSource>(cfg.slow_tcp_port,
                                                      cfg.slow_venue_id));
        sources.push_back(std::make_unique<TcpSource>(cfg.legb_tcp_port,
                                                      cfg.legb_venue_id));
        std::printf("twoleg mode: MT5 feeder v%u :%u + v%u :%u\n",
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
        fc.host               = cfg.cfix_host;
        fc.port               = cfg.cfix_trade_port;
        fc.sender_comp_id     = cfg.cfix_sender_comp_id;
        fc.sender_sub_id      = "TRADE";
        fc.target_comp_id     = cfg.cfix_target_comp_id;
        fc.target_sub_id      = "TRADE";
        fc.username           = cfg.cfix_username;
        fc.volume_in_units    = true;
        fc.omit_time_in_force = true;
        fc.omit_handl_inst    = true;
        if (const char* pw = std::getenv("CFIXAPI_PASSWORD")) fc.password = pw;
        for (std::size_t i = 0; i < symbol_names.size(); ++i)
            fc.symbols.emplace_back(symbol_names[i],
                                    i < cfix_ids.size() ? cfix_ids[i] : cfix_ids.back());
        fix_venue = std::make_unique<FixOrderSession>(fc);
        venue     = fix_venue.get();
    } else if (cfg.order_venue == "fix") {
        FixOrderVenueConfig fc;
        fc.host              = cfg.orderfix_host;
        fc.port              = cfg.orderfix_port;
        fc.sender_comp_id    = cfg.orderfix_sender_comp_id;
        fc.username          = cfg.orderfix_username;
        fc.symbol            = symbol_names.empty() ? "EURUSD" : symbol_names[0];
        if (const char* pw = std::getenv("FIXORDER_PASSWORD")) fc.password = pw;
        fix_venue = std::make_unique<FixOrderSession>(fc);
        venue     = fix_venue.get();
    } else if (cfg.order_venue == "ea") {
        // MT5 EA executors (connectors/mt5/MqlTradeExecutor.mq5): each EA
        // connects to its listener and trades on ORDER|... commands.
        // Venue 2 = broker A (:ea_port), venue 3 = broker B (:ea_port_b,
        // created in twoleg mode). Per-venue id spaces avoid collisions.
        ea_venue = std::make_unique<EaOrderVenue>(cfg.ea_port,
                                                  symbol_names.empty()
                                                      ? "EURUSD"
                                                      : symbol_names[0],
                                                  1000000);
        venue    = ea_venue.get();
        multi.set_route(cfg.slow_venue_id, venue);
        std::printf("ea executor A: listening :%u (venue %u)\n",
                    static_cast<unsigned>(cfg.ea_port), cfg.slow_venue_id);
        if (cfg.mode == "twoleg") {
            ea_venue_b = std::make_unique<EaOrderVenue>(cfg.ea_port_b,
                                                        symbol_names.empty()
                                                            ? "EURUSD"
                                                            : symbol_names[0],
                                                        2000000);
            multi.set_route(cfg.legb_venue_id, ea_venue_b.get());
            std::printf("ea executor B: listening :%u (venue %u)\n",
                        static_cast<unsigned>(cfg.ea_port_b),
                        cfg.legb_venue_id);
        }
    }
    std::printf("order venue: %s\n", cfg.order_venue.c_str());

    // Wrap executors: orders dispatch by venue_id (TwoLeg broker A/B), report
    // drains round-robin all members. Single-venue setups see no difference.
    multi.set_fallback(venue);
    multi.add(venue);
    if (ea_venue_b) multi.add(ea_venue_b.get());
    venue = &multi;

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
    std::uint64_t orders_sent_local = 0;
    std::unordered_map<std::uint64_t, SymbolEngine*> order_owner_;
    std::unordered_map<std::uint32_t, Nanos> last_tick_ns;
    const Nanos   stale_limit_ns = static_cast<Nanos>(cfg.stale_limit_sec * 1e9);
    Nanos         lat_sum = 0;
    Nanos         lat_max = 0;
    std::uint64_t lat_n   = 0;
    bool          stale_warned = false;
    bool          route_miss_warned = false;

    const std::int64_t tp_pts =
        static_cast<std::int64_t>(std::llround(cfg.tp_points));
    const std::int64_t sl_pts =
        static_cast<std::int64_t>(std::llround(cfg.sl_points));

    const auto bind_order = [&](std::uint64_t id, SymbolEngine* eng) {
        order_owner_[id] = eng;
        eng->orders_sent++;
        ++orders_sent_local;
        metrics_snap.orders_sent.fetch_add(1, std::memory_order_relaxed);
        metrics_snap.sym_orders[eng->slot].fetch_add(1, std::memory_order_relaxed);
    };

    TickData tick;
    while (true) {
        while (auto rep = venue->poll_report()) {
            SymbolEngine* eng = nullptr;
            {
                const auto it = order_owner_.find(rep->client_order_id);
                if (it != order_owner_.end()) eng = it->second;
            }
            if (eng) {
                // Store pre-update state for online learning feedback
                const double pre_realized = eng->keeper.realized_pnl();
                const bool was_open = eng->keeper.open();

                eng->keeper.on_report(*rep);
                std::printf("EXEC  %-11s [%s] id=%llu filled=%s @ %s | pos=%s "
                            "realized=$%.2f\n",
                            rep->status, eng->name.c_str(),
                            static_cast<unsigned long long>(rep->client_order_id),
                            lots_to_string(rep->filled_qty).c_str(),
                            px_to_string(rep->avg_price).c_str(),
                            lots_to_string(eng->keeper.net_lots()).c_str(),
                            eng->keeper.realized_pnl());

                // --- Online Learning Feedback Integration ---
                // Capture predicted score when order fills (position opens)
                if (std::strcmp(rep->status, "FILLED") == 0 ||
                    std::strcmp(rep->status, "PARTIAL_FILL") == 0) {
                    // Check if this is an entry order (is_exit == false in keeper)
                    const auto it = order_owner_.find(rep->client_order_id);
                    if (it != order_owner_.end()) {
                        SymbolEngine* owner_eng = it->second;
                        if (owner_eng && owner_eng->stg_type == "ml_alpha") {
                            // Try to cast to MlAlphaStrategy to get last score
                            MlAlphaStrategy* ml_stg =
                                dynamic_cast<MlAlphaStrategy*>(owner_eng->strat.get());
                            if (ml_stg) {
                                const double predicted = ml_stg->last_score();
                                entry_predictions[rep->client_order_id] = predicted;
                                std::printf("ML    captured prediction=%.4f for order %llu\n",
                                            predicted, static_cast<unsigned long long>(rep->client_order_id));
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

                    // Update engine PnL history for auto-promoter
                    engine_pnl_history[eng->name] = close_pnl;
                    engine_win_rate[eng->name] = (pnl_delta > 0) ? 1.0 : 0.0;

                    // Find the entry order that opened this position and get its prediction
                    // We need to find which order_id corresponds to this position
                    for (const auto& pred_pair : entry_predictions) {
                        // For simplicity, use the score directly if available
                        double predicted = pred_pair.second;

                        // Online learner update: prediction error = realized - predicted (scaled)
                        if (ml_engines.size() > 0) {
                            // Get features from the ML strategy for gradient update
                            MlAlphaStrategy* ml_stg =
                                dynamic_cast<MlAlphaStrategy*>(eng->strat.get());
                            if (ml_stg) {
                                // Use model features for update
                                MlModel mdl = ml_stg->model();
                                std::vector<double> features = {predicted / 1000.0, 0.0, 0.0, 0.5};
                                if (!mdl.w.empty()) {
                                    online_learner.update(mdl, pnl_delta - (predicted * 10.0), features);
                                    // Update ML online learning metrics
                                    metrics_snap.ml_online_updates_total.fetch_add(1, std::memory_order_relaxed);
                                    metrics_snap.ml_online_updates_pending.store(1, std::memory_order_relaxed);
                                }
                            }
                        }

                        // Cleanup: remove this prediction since position closed
                        entry_predictions.erase(pred_pair.first);
                        break; // Only process one entry prediction per close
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
                if (online_learner.has_updates()) {
                    MlModel updated = online_learner.consume_updates();
                    // Apply updated weights to each ML strategy
                    for (auto& e : engines) {
                        if (auto* ml_stg = dynamic_cast<MlAlphaStrategy*>(e->strat.get())) {
                            ml_stg->model_mut() = updated;
                        }
                    }
                    // Reset pending flag after consuming updates
                    metrics_snap.ml_online_updates_pending.store(0, std::memory_order_relaxed);
                }

                if (rep->client_order_id == eng->entry_order_id && rep->position_id) {
                    eng->open_position_id = rep->position_id;
                    eng->entry_order_id   = 0;
                    eng->entry_filled_ns  = now_ns();
                }
                if (!eng->keeper.open()) {
                    eng->open_position_id = 0;
                    // pair leg closed: re-arm the strategy's entry detection
                    if (eng->stg_type == "twoleg")
                        if (auto* tl = dynamic_cast<TwoLegSpreadStrategy*>(
                                eng->strat.get()))
                            tl->end_pair();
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
        if (tick_writer) tick_writer->write(tick);
        metrics_snap.ticks_popped.store(ticks_popped, std::memory_order_relaxed);
        metrics_snap.ticks_pushed.store(buffer.pushed(), std::memory_order_relaxed);

        last_tick_ns[tick.venue_id] = now_ns();
        if (tick.exchange_ts_ns != 0) {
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

            // exit management per engine — only on the venue this engine
            // trades (TwoLeg: engine A exits on broker-A ticks, B on B)
            if (eng->keeper.open() && !eng->keeper.busy(now_ns()) &&
                tick.venue_id == eng->trade_venue) {
                const Side        pside = eng->keeper.side();
                const Px          pent  = eng->keeper.avg_entry();
                const Px          px    = pside == Side::Buy ? tick.bid : tick.ask;
                bool              exit_now = false;
                std::int64_t      pts = 0;
                if (eng->exit_mode == "combined_gap") {
                    // FH_RegPipe-style combined exit: close the WHOLE pair
                    // when the entry gap narrows by target points (profit) or
                    // widens by stop points (gap stop, closes both legs).
                    pts = static_cast<std::int64_t>(std::llround(
                        eng->strat->dev_metric()));
                    exit_now = pts >= eng->combined_target ||
                               pts <= -eng->combined_stop;
                } else if (eng->exit_mode == "at_mean") {
                    pts = static_cast<std::int64_t>(std::llround(
                        eng->strat->dev_metric()));
                    exit_now = pts <= eng->exit_dev && pts >= -eng->exit_dev;
                } else {
                    pts = pside == Side::Buy ? (px - pent) / point_px
                                             : (pent - px) / point_px;
                    exit_now = pts >= tp_pts || pts <= -sl_pts;
                }
                // dedicated close test: force the exit N seconds after the
                // entry fill, regardless of TP/SL
                if (!exit_now && cfg.close_after_sec > 0 &&
                    eng->entry_filled_ns != 0 &&
                    now_ns() - eng->entry_filled_ns >=
                        static_cast<Nanos>(cfg.close_after_sec) * 1000000000LL) {
                    exit_now = true;
                    pts = pside == Side::Buy ? (px - pent) / point_px
                                             : (pent - px) / point_px;
                }
                if (exit_now) {
                    OrderRequest o{};
                    o.venue_id    = eng->trade_venue;
                    o.side        = pside == Side::Buy ? Side::Sell : Side::Buy;
                    o.qty         = eng->keeper.net_lots() < 0 ? -eng->keeper.net_lots()
                                                               : eng->keeper.net_lots();
                    o.limit_price = px;
                    o.type        = OrderType::Market;
                    o.tif         = TimeInForce::IOC;
                    o.created_ns  = now_ns();
                    o.position_id = eng->open_position_id;
                    std::strncpy(o.symbol, eng->symbol.c_str(), sizeof(o.symbol) - 1);
                    const auto id = venue->send_order(o);
                    if (id != 0) {
                        ++orders_sent_local;
                        bind_order(id, eng);
                        eng->keeper.register_order(id, /*is_exit=*/true, o.side,
                                                   o.qty, px);
                        eng->closes++;
                        metrics_snap.sym_closes[eng->slot].fetch_add(
                            1, std::memory_order_relaxed);
                        std::printf("CLOSE sent [%s] %s @ %s  %+lld pts  id=%llu\n",
                                    eng->name.c_str(),
                                    lots_to_string(o.qty).c_str(),
                                    px_to_string(px).c_str(),
                                    static_cast<long long>(pts),
                                    static_cast<unsigned long long>(id));
                    } else {
                        std::printf("CLOSE rejected by venue (not connected?)\n");
                    }
                }
            }

            eng->strat->on_tick(tick);

            if (auto sig = eng->strat->poll_signal()) {
                // TwoLeg: both engines share the same spread strategy; each
                // executes only the side for its own venue (legacy strategies
                // always signal their own venue, so this is a no-op for them).
                if (sig->venue_id != eng->trade_venue) continue;
                if (eng->keeper.open() || eng->keeper.busy(now_ns()))
                    continue;

                // TwoLeg hedge gate: the pair fires only when BOTH engines
                // are flat — a one-sided entry would leave the book unhedged.
                SymbolEngine* twin = nullptr;
                if (eng->stg_type == "twoleg" && eng->hedge_mirror) {
                    const std::uint32_t mirror_venue =
                        eng->trade_venue == cfg.slow_venue_id
                            ? cfg.legb_venue_id
                            : cfg.slow_venue_id;
                    for (const auto& e2 : engines)
                        if (e2->symbol == eng->symbol &&
                            e2->stg_type == "twoleg" &&
                            e2->trade_venue == mirror_venue)
                            twin = e2.get();
                    if (twin == nullptr || twin == eng ||
                        twin->keeper.open() || twin->keeper.busy(now_ns())) {
                        static Nanos last_pair_skip = 0;
                        if (now_ns() - last_pair_skip > 5000000000LL) {
                            std::printf("SKIP  [%s] hedge pair — twin [%s] not flat\n",
                                        eng->name.c_str(),
                                        twin ? twin->name.c_str() : "?");
                            last_pair_skip = now_ns();
                        }
                        continue;
                    }
                }

                // Hard cap on concurrently open positions per symbol
                // (TwoLeg hedge pair = 2 engines = 2 positions).
                {
                    std::size_t open_count = 0;
                    for (const auto& e2 : engines)
                        if (e2->symbol == eng->symbol && e2->keeper.open())
                            ++open_count;
                    if (open_count >=
                        static_cast<std::size_t>(limits.max_open_positions)) {
                        static Nanos last_cap_warn = 0;
                        if (now_ns() - last_cap_warn > 5000000000LL) {
                            std::printf("SKIP  [%s] max_open_positions=%d reached (%zu open)\n",
                                        eng->symbol.c_str(),
                                        limits.max_open_positions, open_count);
                            last_cap_warn = now_ns();
                        }
                        continue;
                    }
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
                        return true;
                    })();
                if (!both_fresh) {
                    if (!stale_warned) {
                        std::printf("STALE  venue data — entries gated (limit %.1fs)\n",
                                    cfg.stale_limit_sec);
                        stale_warned = true;
                    }
                    metrics_snap.stale_gated.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                stale_warned = false;
                double total_realized = 0.0;
                for (const auto& e : engines)
                    total_realized += e->keeper.realized_pnl();
                if (total_realized < -limits.max_daily_loss) {
                    std::printf("REJECT [%s] max daily loss breached\n",
                                eng->name.c_str());
                    continue;
                }
                if (!eng->risk.validate(*sig, eng->keeper.net_lots(),
                                        eng->keeper.realized_pnl(), now_ns())) {
                    const auto& rej = eng->risk.last_rejection();
                    std::printf("REJECT [%s] %s\n", eng->name.c_str(),
                                rej ? rej->detail : "?");
                    metrics_snap.risk_rejected.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                OrderRequest o{};
                o.venue_id    = sig->venue_id;
                o.side        = sig->side;
                o.qty         = sig->qty;
                o.limit_price = sig->reference_price;
                o.type        = OrderType::Market;
                o.tif         = TimeInForce::FOK;
                o.created_ns  = now_ns();
                std::strncpy(o.symbol, sig->symbol, sizeof(o.symbol) - 1);
                const auto id = venue->send_order(o);
                if (id == 0) {
                    std::printf("OPEN rejected by venue (not connected?)\n");
                    continue;
                }
                bind_order(id, eng);
                eng->keeper.register_order(id, /*is_exit=*/false, sig->side,
                                           sig->qty, sig->reference_price);
                eng->entry_order_id = id;
                std::printf("OPEN  sent [%s] %s ref=%s conf=%.2f id=%llu\n",
                            eng->name.c_str(), lots_to_string(sig->qty).c_str(),
                            px_to_string(sig->reference_price).c_str(),
                            sig->confidence, static_cast<unsigned long long>(id));

                // TwoLeg hedge pair (FH_RegPipe ORDER_INTENT semantics): the
                // gate above guaranteed the twin engine is flat — fire the
                // OPPOSITE entry on the sibling venue so the combined book is
                // market-neutral. The mirror leg exits via its own TP/SL.
                if (eng->stg_type == "twoleg" && eng->hedge_mirror &&
                    twin != nullptr) {
                    OrderRequest m{};
                    m.venue_id = twin->trade_venue;
                    m.side = sig->side == Side::Buy ? Side::Sell : Side::Buy;
                    m.qty        = sig->qty;
                    m.type       = OrderType::Market;
                    m.tif        = TimeInForce::FOK;
                    m.created_ns = now_ns();
                    std::strncpy(m.symbol, sig->symbol, sizeof(m.symbol) - 1);
                        const auto mid = venue->send_order(m);
                        if (mid != 0) {
                            bind_order(mid, twin);
                            twin->keeper.register_order(mid, /*is_exit=*/false,
                                                        m.side, m.qty, 0);
                            twin->entry_order_id = mid;
                            std::printf("MIRROR sent [%s] %s %s id=%llu\n",
                                        twin->name.c_str(),
                                        m.side == Side::Buy ? "BUY" : "SELL",
                                        lots_to_string(m.qty).c_str(),
                                        static_cast<unsigned long long>(mid));
                            // pair is live: freeze the entry gap on BOTH
                            // strategy instances for the combined exit
                            if (auto* tl =
                                    dynamic_cast<TwoLegSpreadStrategy*>(
                                        eng->strat.get()))
                                tl->begin_pair();
                            if (auto* tl2 =
                                    dynamic_cast<TwoLegSpreadStrategy*>(
                                        twin->strat.get()))
                                tl2->begin_pair();
                        } else {
                        std::printf(
                            "WARN  [%s] mirror leg FAILED — book UNHEDGED\n",
                            eng->name.c_str());
                    }
                }
            }
        }
    }

    stop.store(true, std::memory_order_relaxed);
    feed.join();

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
