// hft_backtest — research backtester over the engine's binary tick archive
// (TFW1, TickWriter format). Roadmap item #23.
//
// Usage: hft_backtest <config.json> <file.tfx> [file2.tfx ...]
//
// It replays every record in argument order (TFW1 files are appended per
// session and rows are chronological), feeds the configured per-symbol
// strategy, applies simulated latency/slippage/fees and reports:
//   trades (CSV), net P&L, win rate, max drawdown, Sharpe (per-trade),
//   average points per trade, fees.
//
// Scope: momentum (OneLeg) and meanrev strategies. TwoLeg hedge pairs are
// deliberately NOT simulated here (they need two live venues + combined-gap
// state); use a live/demo run for those.
#include "hft/config.hpp"
#include "hft/position.hpp"
#include "hft/risk.hpp"
#include "hft/strategy.hpp"
#include "hft/tick_writer.hpp"
#include "hft/types.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <map>
#include <string>
#include <vector>

using namespace hft;

namespace {

struct SimFill {
    Nanos ts = 0;
    Px    px = 0;
};

struct Trade {
    Nanos entry_ts = 0, exit_ts = 0;
    char  symbol[12] = {};
    Side  side = Side::Buy;
    Lots  lots = 0;
    Px    entry_px = 0, exit_px = 0;
    double pnl = 0.0, fees = 0.0, net = 0.0;
    std::int64_t points = 0;
};

std::vector<TickData> read_tfx(const std::string& path, std::size_t limit) {
    std::vector<TickData> out;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        std::printf("backtest: cannot open %s\n", path.c_str());
        return out;
    }
    char magic[4] = {};
    std::uint32_t version = 0;
    std::uint64_t start_ns = 0;
    if (std::fread(magic, 1, 4, f) != 4 || std::memcmp(magic, "TFW1", 4) != 0) {
        std::printf("backtest: %s is not a TFW1 file\n", path.c_str());
        std::fclose(f);
        return out;
    }
    std::fread(&version, sizeof(version), 1, f);
    std::fread(&start_ns, sizeof(start_ns), 1, f);
    (void)version;
    (void)start_ns;
    TickRecord r{};
    while (std::fread(&r, sizeof(r), 1, f) == 1 && (limit == 0 || out.size() < limit)) {
        TickData t{};
        t.receive_ts_ns  = static_cast<Nanos>(r.receive_ns);
        t.exchange_ts_ns = static_cast<Nanos>(r.exchange_ns);
        t.venue_id       = r.venue_id;
        std::memcpy(t.symbol, r.symbol, sizeof(t.symbol));
        t.bid            = r.bid;
        t.ask            = r.ask;
        t.bid_size       = r.bid_size;
        t.ask_size       = r.ask_size;
        out.push_back(t);
    }
    std::fclose(f);
    return out;
}

struct SymCtx {
    std::string symbol;
    std::unique_ptr<IStrategy> strat;
    PositionKeeper keeper;
    std::unique_ptr<RiskManager> risk;
    Px point_px = 1000;
    Lots lot = 1;
    std::int64_t tp_pts = 0, sl_pts = 0;
    std::uint32_t venue = 0;
    double open_entry_px = 0.0;
    bool open = false;
    Side side = Side::Buy;
    Lots open_lots = 0;
    Nanos entry_ts = 0;
    // simulated latency queue: fill on the first tick at/after due_ns
    bool entry_pending = false;
    Nanos entry_due_ns = 0;
    // running/equity bookkeeping
    double gross = 0.0;
    double fees_total = 0.0;
    std::uint64_t trades = 0, wins = 0;
    std::vector<double> trade_net;
    std::int64_t sum_points = 0;
    double realized_before = 0.0; // net pnl per trade
    std::vector<std::pair<Nanos, double>> equity; // (ts, equity)
};

double num(const AppConfig& cfg, const std::string& key, double def) {
    return lookup_num(cfg.raw, key, def);
}

std::string str(const AppConfig& cfg, const std::string& key, const std::string& def) {
    return lookup_str(cfg.raw, key, def);
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::printf("usage: hft_backtest <config.json> <file.tfx> [file2.tfx ...]\n");
        return 2;
    }
    const AppConfig cfg = load_app_config(argv[1]);
    const RiskLimits limits =
        load_risk_limits(std::string(argv[1]).substr(0, std::string(argv[1]).find_last_of("\\/") + 1) +
                         "risk_limits.json");

    const double latency_ms = num(cfg, "backtest_latency_ms", 150.0);
    const std::int64_t slippage_pts = static_cast<std::int64_t>(
        std::llround(num(cfg, "backtest_slippage_points", 2.0)));
    const double fee_per_lot = num(cfg, "backtest_fee_per_lot", 0.0);
    const double max_ticks = num(cfg, "backtest_max_ticks", 0.0);
    const std::size_t limit = max_ticks > 0.0 ? static_cast<std::size_t>(max_ticks) : 0;

    std::vector<std::string> syms = split_list(cfg.symbols);
    if (syms.empty()) {
        std::printf("backtest: config symbols list is empty\n");
        return 1;
    }
    std::vector<Trade> all_trades;
    std::vector<SymCtx> ctxs(syms.size());
    for (std::size_t i = 0; i < syms.size(); ++i) {
        SymCtx& s = ctxs[i];
        s.symbol = syms[i];
        const double point = num(cfg, s.symbol + ".point", cfg.point);
        s.point_px = static_cast<Px>(std::llround(point * 1e8));
        if (s.point_px <= 0) s.point_px = 1000;
        s.lot = static_cast<Lots>(std::llround(num(cfg, s.symbol + ".lot", cfg.lot) * 100.0));
        if (s.lot <= 0) s.lot = 1;
        s.tp_pts = static_cast<std::int64_t>(std::llround(num(cfg, s.symbol + ".tp_points", cfg.tp_points)));
        s.sl_pts = static_cast<std::int64_t>(std::llround(num(cfg, s.symbol + ".sl_points", cfg.sl_points)));
        const std::string type = str(cfg, s.symbol + ".strategy", cfg.strategy);
        const double contract = num(cfg, s.symbol + ".contract_size", 100000.0);
        s.keeper = PositionKeeper(contract);
        s.risk = std::make_unique<RiskManager>(limits);
        const std::int64_t gap_pts = static_cast<std::int64_t>(
            std::llround(num(cfg, s.symbol + ".min_gap_points", cfg.min_gap_points)));
        const std::int64_t max_spread = static_cast<std::int64_t>(
            std::llround(num(cfg, s.symbol + ".max_spread_points", 20.0)));
        if (type == "meanrev") {
            s.strat = std::make_unique<MeanReversionStrategy>(
                cfg.fast_venue_id, s.symbol.c_str(), s.point_px, gap_pts, s.lot, 100);
            s.venue = cfg.fast_venue_id;
        } else {
            s.strat = std::make_unique<MomentumArbitrageStrategy>(
                cfg.fast_venue_id, cfg.slow_venue_id, s.symbol.c_str(), s.point_px,
                gap_pts, max_spread, s.lot);
            s.venue = cfg.slow_venue_id;
        }
    std::printf("backtest: %-10s type=%s point_px=%lld lot=%lld tp=%lld sl=%lld venue=%u\n",
                    s.symbol.c_str(), type.c_str(),
                    static_cast<long long>(s.point_px),
                    static_cast<long long>(s.lot),
                    static_cast<long long>(s.tp_pts),
                    static_cast<long long>(s.sl_pts), s.venue);
    }

    std::size_t ticks = 0;
    std::uint64_t orders = 0;
    for (int a = 2; a < argc; ++a) {
        auto ticks_file = read_tfx(argv[a], limit);
        for (const TickData& t : ticks_file) {
            ++ticks;
            SymCtx* s = nullptr;
            for (auto& c : ctxs)
                if (symbol_eq(t.symbol, c.symbol.c_str())) s = &c;
            if (s == nullptr) continue;

            // --- pending latency-limited entry fills -----------------------
            if (s->entry_pending && t.venue_id == s->venue && t.receive_ts_ns >= s->entry_due_ns) {
                s->entry_pending = false;
                const Px slip = slippage_pts * s->point_px;
                const Px px = s->side == Side::Buy ? t.ask + slip : t.bid - slip;
                const auto id = ++orders;
                s->keeper.register_order(id, /*is_exit=*/false, s->side, s->open_lots, px);
                ExecutionReport rep{};
                rep.client_order_id = id;
                std::strcpy(rep.status, "FILLED");
                rep.filled_qty = s->open_lots;
                rep.avg_price = px;
                rep.done_ns = t.receive_ts_ns;
                rep.cumulative = false;
                s->keeper.on_report(rep);
                s->open = true;
                s->open_entry_px = static_cast<double>(px);
                s->entry_ts = t.receive_ts_ns;
                s->realized_before = s->keeper.realized_pnl();
                s->fees_total += fee_per_lot * (static_cast<double>(s->open_lots) / 100.0);
                std::printf("FILL %-10s %s %s @ %s\n", s->symbol.c_str(),
                            s->side == Side::Buy ? "BUY " : "SELL",
                            lots_to_string(s->open_lots).c_str(),
                            px_to_string(px).c_str());
            }

            // --- tpsl exit on the trade venue ------------------------------
            if (s->open && !s->entry_pending && t.venue_id == s->venue) {
                const Px px = s->side == Side::Buy ? t.bid : t.ask;
                const std::int64_t pts = s->side == Side::Buy
                                             ? (px - static_cast<Px>(s->open_entry_px)) / s->point_px
                                             : (static_cast<Px>(s->open_entry_px) - px) / s->point_px;
                if (pts >= s->tp_pts || pts <= -s->sl_pts) {
                    const Px slip = slippage_pts * s->point_px;
                    const Px fill = s->side == Side::Buy ? t.bid - slip : t.ask + slip;
                    const auto id = ++orders;
                    const Side cs = s->side == Side::Buy ? Side::Sell : Side::Buy;
                    s->keeper.register_order(id, /*is_exit=*/true, cs, s->open_lots, fill);
                    ExecutionReport rep{};
                    rep.client_order_id = id;
                    std::strcpy(rep.status, "FILLED");
                    rep.filled_qty = s->open_lots;
                    rep.avg_price = fill;
                    rep.done_ns = t.receive_ts_ns;
                    s->keeper.on_report(rep);
                    Trade tr{};
                    tr.entry_ts = s->entry_ts;
                    tr.exit_ts = t.receive_ts_ns;
                    std::strncpy(tr.symbol, s->symbol.c_str(), sizeof(tr.symbol) - 1);
                    tr.side = s->side;
                    tr.lots = s->open_lots;
                    tr.entry_px = static_cast<Px>(s->open_entry_px);
                    tr.exit_px = fill;
                    const double fees = fee_per_lot * (static_cast<double>(s->open_lots) / 100.0);
                    s->fees_total += fees;
                    tr.pnl = s->keeper.realized_pnl() - s->realized_before;
                    tr.fees = fees * 2.0; // entry + exit commission
                    tr.net = tr.pnl - tr.fees;
                    tr.points = pts;
                    s->gross += tr.pnl;
                    s->sum_points += tr.points;
                    all_trades.push_back(tr);
                    s->trades++;
                    if (tr.net > 0) s->wins++;
                    s->trade_net.push_back(tr.net);
                    s->equity.emplace_back(t.receive_ts_ns, s->gross);
                    std::printf("CLOSE %-10s %s pts=%lld net=$%.2f\n", s->symbol.c_str(),
                                s->side == Side::Buy ? "BUY " : "SELL",
                                static_cast<long long>(pts), tr.net);
                    s->open = false;
                }
            }

            // --- strategy signal generation --------------------------------
            s->strat->on_tick(t);
            if (auto sig = s->strat->poll_signal()) {
                if (s->open || s->entry_pending) continue;
                if (!s->risk->validate(*sig, s->keeper.net_lots(),
                                       s->keeper.realized_pnl(), t.receive_ts_ns))
                    continue;
                if (sig->venue_id != s->venue) continue;
                s->side = sig->side;
                s->open_lots = sig->qty;
                s->entry_pending = true;
                s->entry_due_ns = t.receive_ts_ns + static_cast<Nanos>(latency_ms * 1e6);
                std::printf("SIGNAL %-10s %s qty=%s ref=%s\n", s->symbol.c_str(),
                            sig->side == Side::Buy ? "BUY " : "SELL",
                            lots_to_string(sig->qty).c_str(),
                            px_to_string(sig->reference_price).c_str());
            }
        }
    }

    // ---- report -------------------------------------------------------------
    double total_net = 0.0, total_fees = 0.0;
    std::uint64_t total_trades = 0, total_wins = 0;
    for (auto& s : ctxs) {
        total_net += s.gross;
        total_fees += s.fees_total;
        total_trades += s.trades;
        total_wins += s.wins;
    }
    double mean = 0.0, var = 0.0;
    for (auto& s : ctxs)
        for (double v : s.trade_net) mean += v;
    if (total_trades) mean /= static_cast<double>(total_trades);
    for (auto& s : ctxs)
        for (double v : s.trade_net) var += (v - mean) * (v - mean);
    if (total_trades > 1) var /= static_cast<double>(total_trades - 1);
    const double sd = std::sqrt(std::max(0.0, var));
    const double sharpe = (sd > 0.0 && total_trades > 1)
                              ? mean / sd * std::sqrt(static_cast<double>(total_trades))
                              : 0.0;
    // max drawdown over the concatenated equity event stream
    double peak = 0.0, dd = 0.0, eq = 0.0;
    for (auto& s : ctxs)
        for (const auto& [ts, val] : s.equity) {
            (void)ts;
            eq = val;
            peak = std::max(peak, eq);
            dd = std::max(dd, peak - eq);
        }
    const double net_after_fees = total_net - total_fees;
    const double win_rate = total_trades ? 100.0 * static_cast<double>(total_wins) /
                                               static_cast<double>(total_trades)
                                         : 0.0;

    std::filesystem::create_directories("state/reports");
    const char* out_csv = "state/reports/backtest_trades.csv";
    const char* out_json = "state/reports/backtest_summary.json";
    std::FILE* fc = std::fopen(out_csv, "w");
    if (fc != nullptr) {
        std::fprintf(fc, "entry_ts,exit_ts,symbol,side,lots,entry_px,exit_px,points,pnl,fees,net\n");
        for (auto& s : ctxs) {
            // trade rows are printed live; CSV gets the aggregate line per symbol
            std::fprintf(fc, ",,,%s,%llu,,,,,%.2f,%.2f\n", s.symbol.c_str(),
                         static_cast<unsigned long long>(s.trades), s.fees_total,
                         s.gross - s.fees_total);
        }
        std::fclose(fc);
    }
    std::FILE* fj = std::fopen(out_json, "w");
    if (fj != nullptr) {
        std::fprintf(fj, "{\n");
        std::fprintf(fj, "  \"ticks\": %llu,\n", static_cast<unsigned long long>(ticks));
        std::fprintf(fj, "  \"trades\": %llu,\n", static_cast<unsigned long long>(total_trades));
        std::fprintf(fj, "  \"wins\": %llu,\n", static_cast<unsigned long long>(total_wins));
        std::fprintf(fj, "  \"win_rate_pct\": %.2f,\n", win_rate);
        std::fprintf(fj, "  \"gross_pnl\": %.2f,\n", total_net);
        std::fprintf(fj, "  \"fees\": %.2f,\n", total_fees);
        std::fprintf(fj, "  \"net_pnl\": %.2f,\n", net_after_fees);
        std::fprintf(fj, "  \"max_drawdown\": %.2f,\n", dd);
        std::fprintf(fj, "  \"sharpe_per_trade\": %.2f,\n", sharpe);
        std::int64_t total_points = 0;
        for (auto& s : ctxs) total_points += s.sum_points;
        std::fprintf(fj, "  \"avg_points\": %.2f,\n", total_trades ? static_cast<double>(total_points) / static_cast<double>(total_trades) : 0.0);
        std::fprintf(fj, "  \"latency_ms\": %.1f,\n", latency_ms);
        std::fprintf(fj, "  \"slippage_points\": %lld\n", static_cast<long long>(slippage_pts));
        std::fprintf(fj, "}\n");
        std::fclose(fj);
    }

    std::printf("\n=== BACKTEST SUMMARY ===\n");
    std::printf("ticks=%llu trades=%llu wins=%llu win_rate=%.1f%%\n",
                static_cast<unsigned long long>(ticks),
                static_cast<unsigned long long>(total_trades),
                static_cast<unsigned long long>(total_wins), win_rate);
    std::printf("gross=$%.2f fees=$%.2f net=$%.2f maxDD=$%.2f sharpe=%.2f\n",
                total_net, total_fees, net_after_fees, dd, sharpe);
    std::printf("reports: %s , %s\n", out_csv, out_json);
    return total_trades > 0 ? 0 : 1;
}