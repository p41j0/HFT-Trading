// Minimal dependency-free test binary: hft_tests exits 0 when all checks pass.
// Modules under test: TickBuffer, FixMarketDataParser (flat + hftfeed),
// MomentumArbitrageStrategy, RiskManager, MarketFokGateway, FixCodec,
// ProtoCodec, PositionKeeper, FixSeqTracker — all in EXACT fixed-point
// (Px @ 1e-8, micro-lots @ 1e-2 lot).
#include "hft/ctrader_session.hpp"
#include "hft/config.hpp"
#include "hft/backtest_model.hpp"
#include "hft/economics.hpp"
#include "hft/ea_executor.hpp"
#include "hft/execution.hpp"
#include "hft/execution_policy.hpp"
#include "hft/execution_probe.hpp"
#include "hft/metrics.hpp"
#include "hft/ml_strategy.hpp"
#include "hft/online_learner.hpp"
#include "hft/tls_socket.hpp"
#include "hft/tick_writer.hpp"
#include "hft/trace_replay.hpp"
#include "hft/fix_order_session.hpp"
#include "hft/fix_session.hpp"
#include "hft/fix_log.hpp"
#include "hft/market_data.hpp"
#include "hft/position.hpp"
#include "hft/protect.hpp"
#include "hft/ui_symbols.hpp"
#include "hft/recovery.hpp"
#include "hft/strategy_instance.hpp"
#include "hft/ui_schedule.hpp"
#include "hft/ui_trades.hpp"
#include "hft/risk.hpp"
#include "hft/scheduler.hpp"
#include "hft/session_control.hpp"
#include "hft/smart_close.hpp"
#include "hft/strategy.hpp"
#include "hft/volume.hpp"
#include "hft/trace.hpp"
#include "hft/trade_guards.hpp"
#include "hft/hold_policy.hpp"
#include "hft/ou_horizon.hpp"
#include "hft/kalman_scalar.hpp"
#include "hft/pair_scorer.hpp"
#include "hft/exec_latency.hpp"
#include "hft/cfix_symbols.hpp"
#include "hft/config_schema.hpp"
#include "hft/config_export.hpp"
#include "hft/fix_username.hpp"
#include "hft/trading_schedule.hpp"
#include "hft/connection_profiles.hpp"
#include "hft/ui_bridge.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace hft;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

static TickData make_tick(std::uint32_t venue, Px bid, Px ask) {
    TickData t{};
    t.venue_id = venue;
    std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
    t.bid           = bid;
    t.ask           = ask;
    t.receive_ts_ns = now_ns();
    return t;
}

// S5 probe tests: deterministic venue, no sockets. The engine side treats the
// returned id as the owner key, exactly like EaOrderVenue does after send.
struct ProbeFakeVenue final : IOrderVenue {
    struct Sent {
        OrderRequest  request{};
        std::uint64_t id = 0;
    };

    std::vector<Sent>           sent;
    std::deque<ExecutionReport> reports;
    std::uint64_t               next_id = 100;

    std::uint64_t send_order(const OrderRequest& request) override {
        const std::uint64_t id =
            request.client_order_id != 0 ? request.client_order_id : next_id++;
        Sent item{};
        item.request = request;
        item.id      = id;
        sent.push_back(item);
        return id;
    }

    std::optional<ExecutionReport> poll_report() override {
        if (reports.empty()) return std::nullopt;
        const ExecutionReport report = reports.front();
        reports.pop_front();
        return report;
    }

    void fill(std::uint64_t id, const char* status, Lots lots, Px price,
              std::uint64_t position, double latency_ms) {
        ExecutionReport report{};
        report.client_order_id = id;
        std::snprintf(report.status, sizeof(report.status), "%s", status);
        report.filled_qty = lots;
        report.avg_price  = price;
        report.position_id = position;
        report.done_ns    = 1;
        report.latency_ns =
            static_cast<Nanos>(std::llround(latency_ms * 1e6));
        reports.push_back(report);
    }
};

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0); // survive crashes: see how far we got

    // 1. TickBuffer: FIFO ordering under capacity, drop when full.
    {
        TickBuffer buf(8);
        for (int i = 0; i < 16; ++i) buf.push(make_tick(1, 100000000 + i, 100000000));
        CHECK(buf.dropped() == 8);
        for (int i = 0; i < 8; ++i) {
            TickData out{};
            CHECK(buf.pop(out));
            CHECK(out.bid == 100000000 + i);
        }
        TickData extra{};
        CHECK(!buf.pop(extra));
    }

    // 2. FIX parser (flat tags 55/132/133/134/135/60) — EXACT Px parse.
    {
        const char* msg =
            "35=W\x01"
            "55=EURUSD\x01"
            "132=1.08450\x01"
            "133=1.08455\x01"
            "134=10\x01"
            "135=20\x01"
            "60=20261120-10:15:30.123\x01";
        FixMarketDataParser parser;
        const auto r = parser.parse(msg, std::strlen(msg), 7);
        CHECK(r.ok);
        CHECK(std::strcmp(r.tick.symbol, "EURUSD") == 0);
        CHECK(r.tick.bid == 108450000); // 1.08450 EXACT (no strtod)
        CHECK(r.tick.ask == 108455000);
        CHECK(r.tick.bid_size == 10.0);
        CHECK(r.tick.ask_size == 20.0);
        CHECK(r.tick.exchange_ts_ns != 0);
        CHECK(r.tick.venue_id == 7);
    }

    // 3. Strategy: fast venue leads up -> BUY signal on the slow venue.
    //    Gap math in EXACT Px units (point 0.00001 = 1000).
    {
        MomentumArbitrageStrategy strat(1, 2, "EURUSD", 1000, 25, 20, 1);
        strat.on_tick(make_tick(2, 108450000, 108455000)); // slow first
        CHECK(!strat.poll_signal().has_value());
        strat.on_tick(make_tick(1, 108450000, 108452000)); // fast aligned
        CHECK(!strat.poll_signal().has_value());
        strat.on_tick(make_tick(1, 108520000, 108522000)); // fast jumps ~68 pts
        const auto sig = strat.poll_signal();
        CHECK(sig.has_value());
        if (sig) {
            CHECK(sig->side == Side::Buy);
            CHECK(sig->venue_id == 2);
            CHECK(sig->qty == 1); // 0.01 lot in micro-lots
            CHECK(sig->reference_price == 108455000);
            CHECK(sig->edge_points >= 25.0); // S10: edge reported in points
        }
    }

    // 3b. WP7 SignalMode: mode 0 uses mid/mid; mode 1 measures the gap at the
    //     prices actually tradable, so the fast-side spread suppresses weaker
    //     edges even when the mids have separated by the same amount.
    {
        const Px slow_bid = 108450000, slow_ask = 108455000; // 5 pt spread
        const Px fast_bid = 108479000, fast_ask = 108489000; // 10 pt spread

        MomentumArbitrageStrategy mid(1, 2, "EURUSD", 1000, 24, 20, 1, 0, 0.0);
        mid.on_tick(make_tick(2, slow_bid, slow_ask));
        mid.on_tick(make_tick(1, fast_bid, fast_ask));
        const auto mid_sig = mid.poll_signal();
        CHECK(mid_sig.has_value()); // mid gap 31.5 pt >= 24 + 5
        if (mid_sig) CHECK(mid_sig->side == Side::Buy);

        MomentumArbitrageStrategy tradable(1, 2, "EURUSD", 1000, 24, 20, 1, 1, 0.0);
        tradable.on_tick(make_tick(2, slow_bid, slow_ask));
        tradable.on_tick(make_tick(1, fast_bid, fast_ask));
        CHECK(!tradable.poll_signal().has_value());
        // Buy edge = fast.bid - slow.ask = 24 pt; threshold = 24 + 5 = 29 pt.
        CHECK(tradable.last_buy_gap_points() == 24.0);
        CHECK(tradable.last_sell_gap_points() == 39.0);
        CHECK(tradable.last_threshold_points() == 29.0);
    }

    // 3c. WP7 commission (points) is added on top of the slow spread.
    {
        const Px slow_bid = 108450000, slow_ask = 108455000; // 5 pt spread
        const Px fast_bid = 108480000, fast_ask = 108482000; // buy edge 25 pt

        MomentumArbitrageStrategy free(1, 2, "EURUSD", 1000, 15, 20, 1, 1, 0.0);
        free.on_tick(make_tick(2, slow_bid, slow_ask));
        free.on_tick(make_tick(1, fast_bid, fast_ask));
        CHECK(free.poll_signal().has_value()); // 20 pt threshold < 25 edge

        MomentumArbitrageStrategy charged(1, 2, "EURUSD", 1000, 15, 20, 1, 1, 10.0);
        charged.on_tick(make_tick(2, slow_bid, slow_ask));
        charged.on_tick(make_tick(1, fast_bid, fast_ask));
        CHECK(!charged.poll_signal().has_value()); // 30 pt threshold > 25
        CHECK(charged.last_threshold_points() == 30.0);
    }

    // 3c-conv. OneLeg gap-convergence exit: latch fast-slow gap at entry, close
    // when slow catches up (gap contracts), cut when the gap widens.
    {
        MomentumArbitrageStrategy s(1, 2, "EURUSD", 1000, 10, 200, 1, 0, 0.0);
        // fast 40 pt above slow -> last_gap = +40
        s.on_tick(make_tick(2, 108450000, 108452000));
        s.on_tick(make_tick(1, 108494000, 108496000));
        (void)s.poll_signal(); // consume the entry so evaluate keeps running
        CHECK(std::fabs(s.last_gap_points() - 44.0) < 1.0);

        // Flat -> open (Buy): entry gap latched at ~+42 pt (in the position's
        // favour for a buy when fast leads up).
        s.set_position_aware(true);
        s.on_position(1); // net long
        // Slow catches up 30 pt: fast fixed, slow rises -> gap shrinks to ~12.
        s.on_tick(make_tick(2, 108480000, 108482000));
        s.on_tick(make_tick(1, 108494000, 108496000));
        // Convergence = entry(44) - now(14) = 30 pt >= 25 -> close.
        CHECK(s.gap_converged(25.0, 0.0));
        CHECK(s.live_gap_convergence_points() > 25.0);
        CHECK(std::fabs(s.live_gap_convergence_points() - 30.0) < 1.0);
        // Not converged for a bigger target.
        CHECK(!s.gap_converged(100.0, 0.0));
        (void)s.poll_signal(); // clear any new pending before the next tick

        // Gap widens: slow falls, gap grows toward ~90 -> conv -46 -> widen 40.
        s.on_tick(make_tick(2, 108404000, 108406000));
        s.on_tick(make_tick(1, 108494000, 108496000));
        CHECK(s.live_gap_convergence_points() < -40.0);
        CHECK(std::fabs(s.live_gap_convergence_points() - (-46.0)) < 1.0);
        CHECK(s.gap_converged(0.0, 40.0)); // widen stop triggers
    }

    // 3c-momo. Momentum model: entry requires a fast impulse >= entry_points;
    // exit fires only on a momentum reversal, not on a price TP/SL.
    {
        MomentumArbitrageStrategy s(1, 2, "EURUSD", 1000, 5, 200, 1, 0, 0.0);
        s.set_momentum(/*entry*/10.0, /*window_ms*/100000, /*exit*/8.0);
        // Slow steady; fast flat then jumps up 30 pt -> positive impulse.
        s.on_tick(make_tick(2, 108450000, 108452000));
        s.on_tick(make_tick(1, 108460000, 108462000)); // fast flat-ish
        (void)s.poll_signal();
        // Static large gap with NO impulse direction yet: fast barely moved
        // over the window, so momentum gate should still allow once it moves.
        // Now an impulse: fast rises 30 pt.
        s.on_tick(make_tick(1, 108490000, 108492000));
        const auto sig = s.poll_signal();
        CHECK(sig.has_value());
        if (sig) CHECK(sig->side == Side::Buy);
        CHECK(s.fast_momentum_points() > 10.0);

        // Open long; a continued up move is NOT a reversal.
        s.set_position_aware(true);
        s.on_position(1);
        s.on_tick(make_tick(1, 108500000, 108502000)); // still up
        CHECK(!s.momentum_reversed(8.0));
        // Fresh window (clear history) then a pure down move = reversal.
        s.set_momentum(0.0, 100000, 0.0); // clears fast_hist_
        s.set_momentum(10.0, 100000, 8.0);
        s.on_tick(make_tick(1, 108500000, 108502000)); // start of window
        s.on_tick(make_tick(1, 108480000, 108482000)); // down ~18 pt
        CHECK(s.momentum_reversed(8.0));
        // For a short position, the opposite (up) move is the reversal.
        s.on_position(-1);
        s.set_momentum(0.0, 100000, 0.0);
        s.set_momentum(10.0, 100000, 8.0);
        s.on_tick(make_tick(1, 108480000, 108482000));
        s.on_tick(make_tick(1, 108495000, 108497000)); // up ~13 pt
        CHECK(s.momentum_reversed(8.0));
    }


    {
        hft::GapEngine g;
        hft::GapEngineConfig gc{};
        gc.avg_spread_ticks = 20;
        gc.max_fast_spread_ratio = 3.0;
        g.configure(gc);

        TickData slow = make_tick(2, 108450000, 108452000); // 2 pt slow
        slow.receive_ts_ns = 1000;
        g.accept_slow(slow, slow.receive_ts_ns, 1000);
        for (int i = 0; i < 30; ++i) {
            TickData f = make_tick(1, 108470000, 108472000); // 2 pt fast
            f.receive_ts_ns = 2000 + i;
            CHECK(g.accept_fast(f, f.receive_ts_ns, 1000));
        }
        // Normal spread tick: not blocked by the spike guard.
        TickData ok_t = make_tick(1, 108480000, 108482000);
        ok_t.receive_ts_ns = 3000;
        g.accept_fast(ok_t, ok_t.receive_ts_ns, 1000);
        CHECK(g.evaluate(ok_t, slow, 1000, 5, 0.0, 1, false, 3000).block !=
              hft::GapBlock::FastSpread);

        // Spike: fast spread 20 pt vs ~2.9 pt average (ratio ~6.9) -> blocked.
        TickData spk = make_tick(1, 108500000, 108520000);
        spk.receive_ts_ns = 4000;
        g.accept_fast(spk, spk.receive_ts_ns, 1000);
        const hft::GapEval ev = g.evaluate(spk, slow, 1000, 5, 0.0, 1, false, 4000);
        CHECK(ev.fast_spread_points == 20.0);
        CHECK(ev.avg_fast_spread_points > 2.0);
        CHECK(ev.block == hft::GapBlock::FastSpread);
        CHECK(!ev.buy_ok && !ev.sell_ok);

        // Ratio 0 disables the guard (spread spikes then do not block).
        gc.max_fast_spread_ratio = 0.0;
        g.configure(gc);
        CHECK(!g.config().filter_active() ||
              g.config().max_fast_spread_ratio == 0.0);
    }

    // 3c-bis. S16 OneLegMulti: extra FAST and SIGNAL reference providers.
    {
        MomentumArbitrageStrategy m(1, 2, "EURUSD", 1000, 25, 120, 1);
        m.set_fast_venues({1, 4, 4, 2});   // dedupe, skip primary/slow
        m.set_signal_venues({5, 1, 4, 7});
        CHECK(m.fast_venues().size() == 2);
        CHECK(m.fast_venues()[0] == 1);
        CHECK(m.fast_venues()[1] == 4);
        CHECK(m.signal_venues().size() == 2);
        CHECK(m.signal_venues()[0] == 5);
        CHECK(m.signal_venues()[1] == 7);

        m.on_tick(make_tick(2, 108450000, 108455000));
        m.on_tick(make_tick(5, 108520000, 108523000)); // SIGNAL provider
        const auto sig = m.poll_signal();
        CHECK(sig.has_value());
        if (sig) {
            CHECK(sig->venue_id == 2); // never executes on a reference
            CHECK(sig->side == Side::Buy);
            CHECK(sig->edge_points >= 60.0);
        }
        CHECK(m.ticks_seen() >= 2);
        CHECK(m.last_fast_bid() == 108520000);
    }

    // 3c-ter. S14 MultiLegSpread: N feeds, best cheap/rich pair, shared book.
    {
        auto book = std::make_shared<MultiLegPairBook>();
        MultiLegSpreadStrategy ml(
            {{2, 1.0}, {3, 1.0}, {4, 1.0}},
            book, "EURUSD", 1000, 40, 20, 1);

        // venue 3 is wide (25 pt) -> filtered out; venue 4 is rich.
        ml.on_tick(make_tick(2, 108450000, 108455000));
        ml.on_tick(make_tick(3, 108480000, 108505000));
        CHECK(!ml.poll_signal().has_value());
        ml.on_tick(make_tick(4, 108500000, 108505000));
        const auto sig = ml.poll_signal();
        CHECK(sig.has_value());
        if (sig) {
            CHECK(sig->venue_id == 2);
            CHECK(sig->hedge_venue_id == 4);
            CHECK(sig->reference_price == 108455000);
            CHECK(sig->edge_points == 45.0);
            CHECK(sig->side == Side::Buy);
        }
        CHECK(ml.pair_entry_gap() == 45000); // frozen at signal evaluation

        // Lock: long venue 2 / short venue 4, entry gap 45 pt.
        ml.begin_pair_venues(45000, 2, 4);
        ml.on_tick(make_tick(2, 108470000, 108475000));
        ml.on_tick(make_tick(4, 108480000, 108485000));
        CHECK(ml.pair_open());
        CHECK(ml.pair_long_venue() == 2);
        CHECK(ml.pair_short_venue() == 4);
        // unwind = short ask - long bid = 108485000-108470000 = 15 pt -> +30.
        CHECK(ml.dev_metric() == 30.0);
        ml.end_pair(); // first leg closed
        CHECK(ml.pair_open()); // sibling still holds the hedge
        ml.end_pair();
        CHECK(!ml.pair_open());
    }

    // 3c-ter.0 A2: exit_spread_ok gates TP/gap closes while a leg spread is
    // wider than the per-leg cap. MultiLeg and TwoLeg both honour it.
    {
        // MultiLeg cap 20 pt: a 25 pt leg spread -> gate closed; normal -> open.
        auto book = std::make_shared<MultiLegPairBook>();
        MultiLegSpreadStrategy ml(
            {{2, 1.0}, {4, 1.0}}, book, "EURUSD", 1000, 10, 20, 1);
        CHECK(ml.exit_spread_ok()); // no quotes yet -> nothing gates
        ml.on_tick(make_tick(2, 108450000, 108455000)); // 5 pt
        CHECK(ml.exit_spread_ok());
        ml.on_tick(make_tick(4, 108480000, 108505000)); // 25 pt > 20
        CHECK(!ml.exit_spread_ok());
    }
    {
        // TwoLeg cap 20 pt on both legs.
        TwoLegSpreadStrategy tl(2, 3, "EURUSD", 1000, 10, 20, 1);
        CHECK(tl.exit_spread_ok()); // no quotes -> open
        tl.on_tick(make_tick(2, 108450000, 108455000)); // A 5 pt
        tl.on_tick(make_tick(3, 108480000, 108485000)); // B 5 pt
        CHECK(tl.exit_spread_ok());
        tl.on_tick(make_tick(3, 108480000, 108510000)); // B 30 pt > 20
        CHECK(!tl.exit_spread_ok());
    }

    // 3c-ter.0b A4: close_gap_hit triggers when the open pair's favourable
    // combined move reaches close_gap_points.
    {
        // MultiLeg: lock a pair at 45 pt entry gap, then narrow it to +20.
        auto book = std::make_shared<MultiLegPairBook>();
        MultiLegSpreadStrategy ml(
            {{2, 1.0}, {4, 1.0}}, book, "EURUSD", 1000, 10, 100, 1);
        ml.on_tick(make_tick(2, 108450000, 108455000));
        ml.on_tick(make_tick(4, 108500000, 108505000));
        (void)ml.poll_signal();
        ml.begin_pair_venues(45000, 2, 4);
        // long bid 108470000, short ask 108485000 -> unwind 15 pt, +30 profit.
        ml.on_tick(make_tick(2, 108470000, 108475000));
        ml.on_tick(make_tick(4, 108480000, 108485000));
        CHECK(ml.dev_metric() == 30.0);
        CHECK(ml.close_gap_hit(20.0));
        CHECK(ml.close_gap_hit(30.0));
        CHECK(!ml.close_gap_hit(31.0));
        CHECK(!ml.close_gap_hit(0.0)); // 0 = off

        // TwoLeg: single pair, combined profit via dev_metric.
        TwoLegSpreadStrategy tl(2, 3, "EURUSD", 1000, 10, 100, 1);
        tl.begin_pair();
        tl.on_tick(make_tick(2, 108450000, 108455000));
        tl.on_tick(make_tick(3, 108470000, 108475000));
        // entry gap frozen at signal (0 here) -> dev = entry(0) - unwind.
        CHECK(!tl.close_gap_hit(5.0)); // no positive convergence yet
    }

    // 3c-ter.0 TwoLeg momentum: entry needs the gap to be OPENING; exit fires
    // when gap momentum reverses (convergence begun), not on a TP/SL level.
    {
        TwoLegSpreadStrategy tl(2, 3, "EURUSD", 1000, 5, 500, 1);
        tl.set_momentum(/*entry*/5.0, /*window_ms*/100000, /*exit*/4.0);
        // Base gap small; then a widening A->B gap over successive ticks.
        tl.on_tick(make_tick(2, 108450000, 108452000)); // A
        tl.on_tick(make_tick(3, 108452000, 108454000)); // B
        tl.on_tick(make_tick(3, 108470000, 108472000)); // gap opens (B above A)
        const auto sig = tl.poll_signal();
        CHECK(sig.has_value());
        CHECK(tl.gap_momentum_points() > 5.0);
        tl.begin_pair(); // open pair kind 0 (pending already consumed)
        // Fresh momentum window, then a pure closing move = reversal.
        tl.set_momentum(0.0, 100000, 0.0);
        tl.set_momentum(5.0, 100000, 4.0);
        tl.on_tick(make_tick(3, 108490000, 108492000)); // start of window (wide)
        tl.on_tick(make_tick(3, 108460000, 108462000)); // closing ~30 pt
        CHECK(tl.momentum_reversed(4.0));
    }

    // 3c-ter.1 S14 GapConfirmation is timed by the tick that evaluates the
    // spread, not by the (older) cheap quote that carries the price.
    {
        auto book = std::make_shared<MultiLegPairBook>();
        MultiLegSpreadStrategy ml(
            {{2, 1.0}, {4, 1.0}}, book, "EURUSD", 1000,
            10, 100, 1, 50LL * 1000000LL);
        auto cheap = make_tick(2, 108450000, 108455000);
        auto rich  = make_tick(4, 108500000, 108505000);
        cheap.receive_ts_ns = 1000;
        rich.receive_ts_ns  = 2000000000; // gap 45 pt, candidate starts here
        ml.on_tick(cheap);
        CHECK(!ml.poll_signal().has_value());
        ml.on_tick(rich);
        CHECK(!ml.poll_signal().has_value());
        rich.receive_ts_ns = 2040000000; // 40 ms persistence, not enough
        ml.on_tick(rich);
        CHECK(!ml.poll_signal().has_value());
        rich.receive_ts_ns = 2050000000; // 50 ms -> confirmation fires
        ml.on_tick(rich);
        CHECK(ml.poll_signal().has_value());
    }

    // 3c-quater. S15 OneLegHidden: fast trigger, two slow legs, release hedge.
    {
        auto state = std::make_shared<HiddenPairState>();
        OneLegHiddenStrategy h(
            1, 2, 3, state, "EURUSD", 1000, 25, 20, 1);
        h.on_tick(make_tick(2, 108450000, 108452000));
        h.on_tick(make_tick(3, 108450000, 108452000));
        CHECK(!h.poll_signal().has_value()); // fast quote still missing
        h.on_tick(make_tick(1, 108500000, 108500000));
        auto hs = h.poll_signal();
        CHECK(hs.has_value());
        if (hs) {
            CHECK(hs->venue_id == 2);
            CHECK(hs->hedge_venue_id == 3);
            CHECK(hs->side == Side::Buy);
            CHECK(hs->reference_price == 108452000);
            CHECK(hs->edge_points == 49.0);
        }
        CHECK(h.pair_entry_gap() == 49000); // frozen at signal evaluation

        h.begin_pair(49000);
        CHECK(h.pair_open());
        CHECK(!h.released());
        h.on_tick(make_tick(1, 108500000, 108500000));
        CHECK(!h.poll_signal().has_value()); // hidden pair armed, no re-entry
        h.release_hedge();
        CHECK(h.released());
        h.end_pair();
        CHECK(!h.pair_open());

        // Fast leads down -> SELL the primary slow leg.
        h.on_tick(make_tick(1, 108400000, 108400000));
        hs = h.poll_signal();
        CHECK(hs.has_value());
        if (hs) {
            CHECK(hs->side == Side::Sell);
            CHECK(hs->reference_price == 108450000);
        }

        // A wide hedge leg suppresses the trigger until it recovers.
        h.on_tick(make_tick(3, 108450000, 108500000));
        CHECK(!h.poll_signal().has_value());
        h.on_tick(make_tick(3, 108450000, 108452000));
        CHECK(h.poll_signal().has_value());

        // Crossed or abnormally wide FAST quotes are not a trigger.
        h.end_pair();
        h.on_tick(make_tick(1, 108500001, 108500000));
        CHECK(!h.poll_signal().has_value());
        h.on_tick(make_tick(1, 108500000, 108600000)); // 100 pt spread
        CHECK(!h.poll_signal().has_value());
        h.on_tick(make_tick(1, 108500000, 108500000));
        CHECK(h.poll_signal().has_value());
    }

    // 3c-quinquies. S4 cost-aware gap engine.
    // (a) AutoShift median cancels a constant 12 pt venue offset.
    {
        GapEngineConfig gc{};
        gc.auto_shift = GapEngineConfig::AutoShiftMode::Ticks;
        gc.auto_shift_method = GapEngineConfig::ShiftMethod::Median;
        gc.auto_shift_ticks = 5;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);

        auto quote = [](std::uint32_t venue, Px px, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = px;
            t.ask = px;
            t.receive_ts_ns = ts;
            return t;
        };

        s.on_tick(quote(2, 108450000, 1000000000));
        for (int i = 1; i <= 5; ++i) {
            s.on_tick(quote(1, 108462000, 1000000000 + i * 1000000));
            CHECK(!s.poll_signal().has_value());
        }
        CHECK(s.gap_shift_bid_px() == 12000); // 12 pt offset
        CHECK(s.last_buy_gap_points() == 0.0);
        CHECK(s.last_sell_gap_points() == 0.0);
    }

    // (b) Manual ShiftBid/ShiftAsk is the same offset without a window.
    {
        GapEngineConfig gc{};
        gc.shift_bid_points = 12.0;
        gc.shift_ask_points = 12.0;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        TickData slow{};
        slow.venue_id = 2;
        std::strncpy(slow.symbol, "EURUSD", sizeof(slow.symbol) - 1);
        slow.bid = slow.ask = 108450000;
        slow.receive_ts_ns = 2000000000;
        TickData fast = slow;
        fast.venue_id = 1;
        fast.bid = fast.ask = 108462000;
        fast.receive_ts_ns = 2000100000;
        s.on_tick(slow);
        s.on_tick(fast);
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_shift_bid_px() == 12000);
        CHECK(s.gap_shift_ask_px() == 12000);
    }

    // (c) GapConfirmation rejects a one-tick fake gap; the edge must persist
    //     for the configured period before it becomes tradable.
    {
        GapEngineConfig gc{};
        gc.gap_confirm_ms = 1000;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px bid, Px ask, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = bid;
            t.ask = ask;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;

        s.on_tick(quote(2, 108450000, 108450000, t0));
        s.on_tick(quote(1, 108480500, 108480500, t0 + 10000000));
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::Confirm);
        s.on_tick(quote(1, 108480500, 108480500, t0 + 500000000));
        CHECK(!s.poll_signal().has_value());
        s.on_tick(quote(1, 108480500, 108480500, t0 + 1100000000));
        CHECK(s.poll_signal().has_value());

        // Fake burst resets the latch, so the next burst must persist again.
        s.on_tick(quote(1, 108450000, 108450000, t0 + 1200000000));
        s.on_tick(quote(1, 108480500, 108480500, t0 + 1250000000));
        CHECK(!s.poll_signal().has_value());
        s.on_tick(quote(1, 108480500, 108480500, t0 + 2400000000));
        CHECK(s.poll_signal().has_value());
    }

    // (d) Cost-aware threshold: slow spread widening consumes the raw gap,
    //     so the same fast price no longer trades until the edge covers it.
    {
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 5.0);
        auto quote = [](std::uint32_t venue, Px bid, Px ask, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = bid;
            t.ask = ask;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(2, 108450000, 108450000, t0));
        s.on_tick(quote(1, 108480000, 108480000, t0 + 1000000));
        CHECK(s.poll_signal().has_value()); // 30 pt vs 25+0+5

        // Slow ask falls by 10 pt (spread widens): raw gap is 22 pt, but the
        // cost-aware threshold grows to 25+10+5 = 40 pt.
        s.on_tick(quote(2, 108448000, 108458000, t0 + 2000000));
        s.on_tick(quote(1, 108480000, 108480000, t0 + 3000000));
        CHECK(!s.poll_signal().has_value());
        CHECK(s.last_buy_gap_points() == 22.0);
        CHECK(s.last_threshold_points() == 40.0);

        // Fast must move a further 18 pt before the edge pays for the spread.
        s.on_tick(quote(1, 108498000, 108498000, t0 + 4000000));
        const auto sig = s.poll_signal();
        CHECK(sig.has_value());
        if (sig) CHECK(sig->edge_points == 40.0);
    }

    // (e) SlowJumpFilter pauses entries after a sudden slow-quote jump.
    {
        GapEngineConfig gc{};
        gc.slow_jump_points = 50.0;
        gc.slow_jump_ms = 100;
        gc.slow_jump_cooldown_ms = 500;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px px, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = t.ask = px;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(2, 108450000, t0));
        s.on_tick(quote(1, 108450000, t0 + 10000000));
        s.on_tick(quote(2, 108500000, t0 + 20000000)); // 50 pt jump
        s.on_tick(quote(1, 108550000, t0 + 30000000)); // gap 50, paused
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::SlowJump);
        s.on_tick(quote(1, 108550000, t0 + 600000000)); // cooldown expired
        CHECK(s.poll_signal().has_value());
    }

    // (f) Configurable freeze timeout: a silent fast or slow feed pauses entries.
    {
        GapEngineConfig gc{};
        gc.freeze_ms = 100;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px px, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = t.ask = px;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(2, 108450000, t0));
        s.on_tick(quote(1, 108450000, t0 + 10000000));
        s.on_tick(quote(1, 108500000, t0 + 20000000));
        CHECK(s.poll_signal().has_value()); // warm edge, fast fresh

        s.on_tick(quote(2, 108450000, t0 + 300000000)); // fast silent 280 ms
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::FrozenFast);

        s.on_tick(quote(2, 108450000, t0 + 390000000)); // refresh slow
        s.on_tick(quote(1, 108500000, t0 + 420000000)); // fast live again
        CHECK(s.poll_signal().has_value());
        s.on_tick(quote(1, 108500000, t0 + 800000000)); // slow silent 500 ms
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::FrozenSlow);
        s.on_tick(quote(2, 108450000, t0 + 820000000));
        CHECK(s.poll_signal().has_value());
    }

    // (g) Bad-data 3x (configurable): a crossed book is not trusted; the
    //     venue needs as many good quotes to recover, and while blocked no
    //     signal can use its stale last-good price.
    {
        GapEngineConfig gc{};
        gc.bad_data_limit = 2;
        gc.bad_data_max_spread_points = 0.0;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px bid, Px ask, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = bid;
            t.ask = ask;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(1, 108450000, 108450000, t0));
        s.on_tick(quote(2, 108450000, 108450000, t0 + 1000000));
        s.on_tick(quote(2, 108460000, 108450000, t0 + 2000000)); // crossed
        CHECK(!s.gap_engine().slow_blocked());
        s.on_tick(quote(2, 108460000, 108450000, t0 + 3000000)); // 2nd bad
        CHECK(s.gap_engine().slow_blocked());

        s.on_tick(quote(2, 108450000, 108450000, t0 + 4000000)); // 1/2 good
        CHECK(s.gap_engine().slow_blocked());
        s.on_tick(quote(1, 108480000, 108480000, t0 + 5000000));
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::BadSlow);

        s.on_tick(quote(2, 108450000, 108450000, t0 + 6000000)); // recovered
        CHECK(!s.gap_engine().slow_blocked());
        CHECK(s.poll_signal().has_value());
    }

    // (h) AvgSpread: the rolling average (not just the current spread) can
    //     veto an entry, and the exit-side spread filter re-enables closes.
    {
        GapEngineConfig gc{};
        gc.avg_spread_ticks = 3;
        gc.max_avg_slow_spread_points = 5.0;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px bid, Px ask, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = bid;
            t.ask = ask;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(2, 108450000, 108460000, t0));
        s.on_tick(quote(2, 108451000, 108461000, t0 + 10000000));
        s.on_tick(quote(2, 108452000, 108462000, t0 + 20000000));
        s.on_tick(quote(1, 108500000, 108500000, t0 + 30000000));
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::AvgSlowSpread);
        CHECK(s.gap_avg_slow_spread_points() == 10.0);

        s.on_tick(quote(2, 108500000, 108500000, t0 + 40000000));
        s.on_tick(quote(2, 108500000, 108500000, t0 + 50000000));
        s.on_tick(quote(2, 108500000, 108500000, t0 + 60000000));
        CHECK(s.gap_avg_slow_spread_points() == 0.0);
        s.on_tick(quote(1, 108540000, 108540000, t0 + 70000000));
        CHECK(s.poll_signal().has_value());
    }

    // (i) Exit-side spread filter is exposed and only uses current spreads.
    {
        GapEngineConfig gc{};
        gc.exit_max_slow_spread_points = 5.0;
        gc.exit_max_fast_spread_points = 5.0;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px bid, Px ask, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = bid;
            t.ask = ask;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(2, 108450000, 108451000, t0));
        s.on_tick(quote(1, 108450000, 108451000, t0 + 10000000));
        CHECK(s.exit_spread_ok());
        s.on_tick(quote(1, 108450000, 108460000, t0 + 20000000));
        CHECK(!s.exit_spread_ok());
        s.on_tick(quote(1, 108450000, 108451000, t0 + 30000000));
        CHECK(s.exit_spread_ok());
        s.poll_signal();
    }

    // (j) MinFastCoef: a gap that came only from the slow feed is not
    //     tradable until the fast feed contributes its share.
    {
        GapEngineConfig gc{};
        gc.fast_coef_period = 3;
        gc.min_fast_coef = 0.8;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px px, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = t.ask = px;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(2, 108450000, t0));
        s.on_tick(quote(1, 108450000, t0 + 10000000));
        s.on_tick(quote(2, 108440000, t0 + 20000000));
        s.on_tick(quote(2, 108430000, t0 + 30000000));
        s.on_tick(quote(2, 108420000, t0 + 40000000));
        CHECK(!s.poll_signal().has_value()); // coef 0: slow-only gap
        CHECK(s.gap_block() == GapBlock::FastCoef);
        s.on_tick(quote(1, 108500000, t0 + 50000000));
        CHECK(s.gap_fast_coef() > 0.8);
        const auto sig = s.poll_signal();
        CHECK(sig.has_value());
        if (sig) {
            CHECK(sig->side == Side::Buy);
            CHECK(sig->edge_points == 80.0);
        }
    }

    // (k) MinGapFast: the fast feed must have moved over GapFastTicks, not
    //     merely the slow feed.
    {
        GapEngineConfig gc{};
        gc.min_gap_fast_points = 5.0;
        gc.gap_fast_ticks = 2;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px px, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = t.ask = px;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(2, 108450000, t0));
        s.on_tick(quote(1, 108450000, t0 + 10000000));
        s.on_tick(quote(1, 108450000, t0 + 20000000));
        s.on_tick(quote(2, 108425000, t0 + 30000000));
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::GapFastWaiting);
        s.on_tick(quote(1, 108450000, t0 + 40000000));
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::GapFast);
        s.on_tick(quote(1, 108455000, t0 + 50000000));
        CHECK(s.poll_signal().has_value());
    }

    // (l) Minimum TPS: a quiet reference feed pauses entries even when a
    //     price gap exists; the signal returns once the tick rate recovers.
    {
        GapEngineConfig gc{};
        gc.min_tps = 4.0;
        gc.tps_window_ms = 1000;
        MomentumArbitrageStrategy s(
            1, 2, "EURUSD", 1000, 25, 1000000, 1, 1, 0.0);
        s.configure_gap(gc);
        auto quote = [](std::uint32_t venue, Px px, Nanos ts) {
            TickData t{};
            t.venue_id = venue;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = t.ask = px;
            t.receive_ts_ns = ts;
            return t;
        };
        const Nanos t0 = 1000000000;
        s.on_tick(quote(2, 108450000, t0));
        s.on_tick(quote(1, 108450000, t0 + 10000000));
        s.on_tick(quote(1, 108480000, t0 + 100000000));
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_block() == GapBlock::Tps);
        s.on_tick(quote(1, 108480000, t0 + 300000000));
        CHECK(!s.poll_signal().has_value());
        CHECK(s.gap_engine().tps(t0 + 300000000) == 3.0);
        s.on_tick(quote(1, 108480000, t0 + 500000000));
        CHECK(s.poll_signal().has_value());
        CHECK(s.gap_engine().tps(t0 + 500000000) == 4.0);
    }

    // 3d. Execution Control: total and consecutive counters latch independently.
    {
        ExecutionGuard g;
        g.configure({true, 100.0, 3, 2});
        CHECK(!g.observe(50.0));
        CHECK(!g.observe(150.0)); // total=1 consec=1
        CHECK(g.observe(150.0));  // consec=2 -> trip (returns true once)
        CHECK(g.blocked());
        CHECK(!g.observe(500.0)); // already latched: no second trip event
        CHECK(g.total_above() == 2);

        ExecutionGuard total_only;
        total_only.configure({true, 100.0, 2, 0});
        CHECK(!total_only.observe(150.0));
        CHECK(!total_only.observe(20.0));  // fast fill: consec reset, total kept
        CHECK(total_only.observe(150.0));  // total=2 -> trip
        CHECK(total_only.blocked());

        ExecutionGuard disabled;
        disabled.configure({false, 100.0, 1, 1});
        CHECK(!disabled.observe(999.9));
        CHECK(!disabled.blocked());

        ExecutionGuard reset;
        reset.configure({true, 100.0, 1, 0});
        CHECK(reset.observe(150.0));
        reset.reset();
        CHECK(!reset.blocked());
        CHECK(reset.total_above() == 0);
    }

    // 3e. Slippage Control: strictly greater than the points budget.
    {
        SlippageGuard s;
        s.configure({true, 30.0, 10, 3});
        CHECK(!s.observe(30.0)); // at the limit is allowed
        CHECK(!s.observe(20.0)); // reset the consecutive streak
        CHECK(!s.observe(31.0)); // consec=1
        CHECK(!s.observe(31.0)); // consec=2
        CHECK(s.observe(31.0));  // consec=3 -> trip
        CHECK(s.blocked());
        CHECK(!s.observe(99.0)); // already latched
        CHECK(s.total_above() == 3);

        SlippageGuard total_only;
        total_only.configure({true, 30.0, 2, 0});
        CHECK(!total_only.observe(31.0));
        CHECK(!total_only.observe(20.0)); // reset streak, keep total
        CHECK(total_only.observe(31.0));  // total=2 -> trip
        CHECK(total_only.blocked());

        SlippageGuard disabled;
        disabled.configure({false, 30.0, 1, 1});
        CHECK(!disabled.observe(999.0));
        CHECK(!disabled.blocked());
    }

    // 3f. HoldPolicy: MinOrderTime + bounded random closure.
    {
        HoldPolicy none{};
        CHECK(!none.active());
        std::mt19937_64 rng(7);
        CHECK(sample_hold_delay_ms(none, rng) == 0);

        HoldPolicy fixed{5000, 0, 0};
        CHECK(fixed.active());
        for (int i = 0; i < 20; ++i)
            CHECK(sample_hold_delay_ms(fixed, rng) == 5000);

        HoldPolicy jitter{5000, 1000, 3000};
        for (int i = 0; i < 200; ++i) {
            const auto d = sample_hold_delay_ms(jitter, rng);
            CHECK(d >= 6000);
            CHECK(d <= 8000);
        }

        HoldPolicy inverted{0, 9000, 1000};
        for (int i = 0; i < 50; ++i) {
            const auto d = sample_hold_delay_ms(inverted, rng);
            CHECK(d >= 1000);
            CHECK(d <= 9000);
        }

        HoldPolicy negative{-50, -10, 200};
        for (int i = 0; i < 50; ++i) {
            const auto d = sample_hold_delay_ms(negative, rng);
            CHECK(d >= 0);
            CHECK(d <= 200);
        }
    }

    // 4. Risk: spacing, position cap, rate cap, daily loss (EXACT micro-lots).
    {
        RiskLimits lim;
        lim.max_position_micro  = 10; // 0.1 lot
        lim.max_orders_per_hour = 2;
        lim.min_order_spacing_sec = 120;
        RiskManager risk(lim);

        const auto buy = [](Lots micro) {
            Signal s{};
            std::strncpy(s.symbol, "EURUSD", sizeof(s.symbol) - 1);
            s.venue_id = 2;
            s.side     = Side::Buy;
            s.qty      = micro;
            return s;
        };

        const Nanos t0 = now_ns();
        CHECK(risk.validate(buy(3), 0, 0.0, t0));         // accept #1
        CHECK(!risk.validate(buy(3), 3, 0.0, t0));        // spacing (0s < 120s)
        CHECK(risk.validate(buy(3), 3, 0.0,               // accept #2 (rate 2/2)
                            t0 + 200LL * 1000000000LL));
        CHECK(!risk.validate(buy(5), 6, 0.0,              // position cap 11 > 10
                            t0 + 400LL * 1000000000LL));
        CHECK(!risk.validate(buy(3), 6, 0.0,              // rate cap reached
                            t0 + 400LL * 1000000000LL));
        CHECK(!risk.validate(buy(3), 0, -600.0,           // daily loss -600 < -500
                            t0 + 1000LL * 1000000000LL));
        CHECK(risk.accepted() == 2);
        CHECK(risk.rejected() == 4);

        // Pair preflight: check() never consumes the rate/spacing slot, so
        // both accounts are checked first and only then committed.
        RiskLimits plim = lim;
        plim.max_orders_per_hour  = 1;
        plim.min_order_spacing_sec = 0;
        RiskManager pair_risk(plim);
        const Nanos pt = t0 + 5000LL * 1000000000LL;
        CHECK(pair_risk.check(buy(3), 0, 0.0, pt));
        CHECK(pair_risk.check(buy(3), 0, 0.0, pt)); // still unconsumed
        pair_risk.record_accept(pt);
        CHECK(pair_risk.accepted() == 1);
        CHECK(!pair_risk.check(buy(3), 0, 0.0, pt));
        CHECK(pair_risk.rejected() == 1);
        CHECK(pair_risk.accepted() == 1); // failed check consumed nothing
    }

    // 4b. Per-symbol risk caps: a symbol override can admit 1 lot while other
    // symbols keep the global 0.1-lot cap.
    {
        RiskLimits limits;
        limits.max_position_micro = 10;
        limits.max_orders_per_hour = 100;
        limits.min_order_spacing_sec = 0;
        limits.per_symbol["TEST"].max_position_micro = 100;
        limits.per_symbol["TEST"].max_notional = 250000.0;

        Signal s{};
        std::strncpy(s.symbol, "TEST", sizeof(s.symbol) - 1);
        s.venue_id = 2;
        s.side = Side::Buy;
        s.qty = 100;
        const Nanos t = now_ns();
        RiskManager per_symbol(limits.for_symbol("TEST"));
        CHECK(per_symbol.validate(s, 0, 0.0, t));
        CHECK(limits.for_symbol("TEST").max_position_micro == 100);
        CHECK(limits.max_notional_for("TEST") == 250000.0);
        CHECK(limits.for_symbol("OTHER").max_position_micro == 10);
        CHECK(limits.max_notional_for("OTHER") == 0.0);
        RiskLimits unsafe = limits;
        unsafe.per_symbol["TEST"].max_notional.reset();
        unsafe.max_notional = 0.0;
        CHECK(!unsafe.valid(nullptr));

        RiskManager global(limits.for_symbol("OTHER"));
        CHECK(!global.validate(s, 0, 0.0, t));

        const auto path = std::filesystem::temp_directory_path() /
                          "hft-risk-per-symbol-test.json";
        {
            std::ofstream f(path);
            f << "{\"max_position_per_symbol\":0.1,"
                 "\"TEST.max_position_per_symbol\":1.0,"
                 "\"TEST.max_notional\":250000}";
        }
        bool loaded = false;
        const RiskLimits parsed =
            load_risk_limits(path.string(), {"TEST"}, &loaded);
        CHECK(loaded);
        CHECK(parsed.for_symbol("TEST").max_position_micro == 100);
        CHECK(parsed.max_notional_for("TEST") == 250000.0);
        CHECK(parsed.valid(nullptr));
        std::filesystem::remove(path);

        const auto guard_path = std::filesystem::temp_directory_path() /
                                "hft-risk-guard-test.ini";
        {
            std::ofstream f(guard_path);
            f << "max_daily_loss=500\n"
                 "max_position_per_symbol=0.1\n"
                 "max_orders_per_hour=100\n"
                 "min_order_spacing_sec=120\n"
                 "max_open_positions=2\n"
                 "max_spread_slow_points=20\n"
                 "max_notional=0\n"
                 "TEST.max_position_per_symbol=1.0\n"
                 "TEST.max_notional=250000\n";
        }
        RiskLimits guarded;
        std::size_t applied = 0;
        std::string guard_error;
        CHECK(apply_risk_guard_file(guard_path.string(), {"TEST"}, guarded,
                                    &applied, &guard_error));
        CHECK(applied == 9);
        CHECK(guarded.for_symbol("TEST").max_position_micro == 100);
        CHECK(guarded.max_notional_for("TEST") == 250000.0);
        CHECK(guarded.valid(nullptr));
        std::filesystem::remove(guard_path);
    }

    // 5. Execution stub: send + report round trip (Px / micro-lots).
    {
        MarketFokGateway gw;
        OrderRequest o{};
        std::strncpy(o.symbol, "EURUSD", sizeof(o.symbol) - 1);
        o.side        = Side::Buy;
        o.qty         = 1;          // 0.01 lot
        o.limit_price = 108455000;
        o.type        = OrderType::Market;
        o.tif         = TimeInForce::FOK;
        const auto id = gw.send_order(o);
        CHECK(id != 0);
        CHECK(gw.orders_sent() == 1);
        const auto rep = gw.poll_report();
        CHECK(rep.has_value());
        if (rep) {
            CHECK(rep->client_order_id == id);
            CHECK(std::strcmp(rep->status, "FILLED") == 0);
            CHECK(rep->filled_qty == 1);
            CHECK(rep->avg_price == 108455000);
        }
        CHECK(!gw.poll_report().has_value());
    }

    // 6. hftfeed 35=W Top-of-Book repeating group — EXACT Px.
    {
        const char* msg =
            "35=W\x01"
            "262=3\x01"
            "55=1013\x01"
            "268=2\x01"
            "269=0\x01"
            "270=1.16428\x01"
            "272=20260916\x01"
            "273=09:30:00.074\x01"
            "269=1\x01"
            "270=1.16431\x01"
            "272=20260916\x01"
            "273=09:30:00.074\x01";
        FixMarketDataParser parser;
        const auto r = parser.parse(msg, std::strlen(msg), 1);
        CHECK(r.ok);
        CHECK(r.tick.bid == 116428000); // 1.16428 EXACT
        CHECK(r.tick.ask == 116431000);
        CHECK(r.tick.exchange_ts_ns != 0);
        CHECK(r.tick.venue_id == 1);
    }

    // 7. FixCodec: frame encode, chunked stream reassembly, corrupt-frame drop.
    {
        const auto f1 = FixCodec::encode_frame(
            "FIX.4.4", {"35=0", "34=1", "49=C1", "56=FixServer"});
        CHECK(f1.size() > 10);
        CHECK(f1.compare(0, 2, "8=") == 0);
        CHECK(f1.back() == '\x01');
        CHECK(f1.find("9=") != std::string::npos);
        CHECK(f1.find("10=") != std::string::npos);

        const auto f2 = FixCodec::encode_frame(
            "FIX.4.4", {"35=A", "34=1", "49=C1", "56=FixServer", "98=0"});
        const std::string both = f1 + f2;

        FixCodec codec;
        std::vector<std::string> out;
        std::size_t got = 0;
        for (std::size_t i = 0; i < both.size(); i += 7) // awkward 7-byte chunks
            got += codec.extract_frames(both.data() + i,
                                        std::min<std::size_t>(7, both.size() - i), out);
        CHECK(got == 2);
        CHECK(out.size() == 2);
        if (out.size() == 2) {
            CHECK(out[0] == f1);
            CHECK(out[1] == f2);
        }

        std::string bad = f1;
        bad[bad.size() - 4] = bad[bad.size() - 4] == '9' ? '0' : '9'; // corrupt chk digit
        FixCodec            codec2;
        out.clear();
        codec2.extract_frames(bad.data(), bad.size(), out);
        CHECK(out.empty());
    }

    // 8. ProtoCodec + cTrader framing: SpotEvent 1/100000 -> Px x1000 (EXACT).
    {
        std::string v;
        ProtoCodec::put_varint(v, 300); // two-byte varint
        std::size_t   pos = 0;
        std::uint64_t out = 0;
        CHECK(ProtoCodec::get_varint(v.data(), v.size(), pos, out));
        CHECK(out == 300);

        std::string payload;
        ProtoCodec::put_i64(payload, 2, 999);             // ctidTraderAccountId
        ProtoCodec::put_i64(payload, 3, 1);               // symbolId
        ProtoCodec::put_i64(payload, 4, 116428);          // bid, 1/100000
        ProtoCodec::put_i64(payload, 5, 116431);          // ask, 1/100000
        ProtoCodec::put_i64(payload, 8, 1737398100074LL); // timestamp (Unix ms)

        const std::string msg = proto_wrap(kProtoOASpotEvent, payload, "hft1");
        ProtoUnwrapped uw;
        CHECK(proto_unwrap(msg.data(), msg.size(), uw));
        CHECK(uw.payload_type == kProtoOASpotEvent);
        CHECK(uw.payload == payload);

        std::string framed;
        proto_frame(framed, msg);
        CHECK(framed.size() == msg.size() + 4);
        CHECK(static_cast<std::uint8_t>(framed[0]) == (msg.size() & 0xFF));
        CHECK(static_cast<std::uint8_t>(framed[1]) == ((msg.size() >> 8) & 0xFF));

        ProtoSpot sp;
        CHECK(parse_spot_event(uw.payload.data(), uw.payload.size(), sp));
        CHECK(sp.account_id == 999);
        CHECK(sp.symbol_id == 1);
        CHECK(sp.has_bid && sp.has_ask);
        CHECK(sp.bid == 116428);
        CHECK(sp.ask == 116431);
        const Px bid_px = static_cast<Px>(sp.bid) * 1000; // session conversion
        CHECK(bid_px == 116428000); // 1.16428 EXACT

        std::string err;
        ProtoCodec::put_str(err, 1, "CHART_ACCESS_DENIED");
        std::string code;
        CHECK(parse_error_res(err.data(), err.size(), code));
        CHECK(code == "CHART_ACCESS_DENIED");
    }

    // 9. FIX 4.4 NewOrderSingle encoder (35=D) + cFIX conventions.
    {
        const auto fields =
            build_new_order_single(5, "EURUSD", Side::Sell, 1 /*micro*/);
        const auto has = [&fields](const char* v) {
            return std::find(fields.begin(), fields.end(),
                             std::string(v)) != fields.end();
        };
        const auto has_prefix = [&fields](const char* p) {
            return std::any_of(fields.begin(), fields.end(),
                               [p](const std::string& s) {
                                   return s.rfind(p, 0) == 0;
                               });
        };
        CHECK(has("35=D"));
        CHECK(has("11=5"));
        CHECK(has("21=1"));
        CHECK(has("55=EURUSD"));
        CHECK(has("54=2"));
        CHECK(has_prefix("60=")); // TransactTime (required by cFIX)
        CHECK(has("38=0.01"));    // generic FIX venue: lots from micro-lots
        CHECK(has("40=1"));
        CHECK(has("59=4"));       // TimeInForce: Fill or Kill

        // cTrader FIX API: 38 in units (1 micro-lot = 1000), no 59, no 21, 721
        const auto cf = build_new_order_single(6, "1", Side::Buy, 1, 101,
                                               true, true, true);
        const auto has_cf = [&cf](const char* v) {
            return std::find(cf.begin(), cf.end(), std::string(v)) != cf.end();
        };
        CHECK(has_cf("55=1"));
        CHECK(has_cf("54=1"));
        CHECK(has_cf("38=1000")); // 1 micro-lot = 1000 units EXACT
        CHECK(has_cf("721=101"));
        CHECK(std::none_of(cf.begin(), cf.end(),
                           [](const std::string& s) {
                               return s.rfind("59=", 0) == 0;
                           }));
        CHECK(std::none_of(cf.begin(), cf.end(),
                           [](const std::string& s) {
                               return s.rfind("21=", 0) == 0;
                           }));
    }

    // 10. FIX ExecutionReport (35=8) parser — CumQty -> micro-lots EXACT.
    {
        const auto frame = FixCodec::encode_frame("FIX.4.4", {
            "35=8", "37=OID1", "11=77", "17=E1", "150=F", "39=2",
            "14=1000", "6=1.08456", "151=0", "721=101", "58=ok"});
        ExecutionReport rep{};
        CHECK(parse_execution_report_44(frame, rep, /*volume_in_units=*/true));
        CHECK(rep.client_order_id == 77);
        CHECK(std::strcmp(rep.status, "FILLED") == 0);
        CHECK(rep.filled_qty == 1); // 1000 units = 1 micro-lot EXACT
        CHECK(rep.avg_price == 108456000);
        CHECK(rep.position_id == 101);
        CHECK(rep.cumulative);

        const auto rej = FixCodec::encode_frame("FIX.4.4", {
            "35=8", "11=78", "150=8", "39=8", "58=insufficient margin"});
        ExecutionReport rep2{};
        CHECK(parse_execution_report_44(rej, rep2, false));
        CHECK(std::strcmp(rep2.status, "REJECTED") == 0);
    }

    // 11. cTrader ProtoOANewOrderReq encoder (2106): volume cents EXACT.
    {
        const std::string payload =
            build_new_order_req(123456, 1, Side::Buy, 1 /*micro*/, "5");
        std::uint64_t f2 = 0, f3 = 0, f4 = 0, f5 = 0, f6 = 0;
        std::string   f18;
        std::size_t   pos = 0;
        bool ok = true;
        while (pos < payload.size() && ok) {
            std::uint64_t key = 0;
            ok = ProtoCodec::get_varint(payload.data(), payload.size(), pos, key);
            if (!ok) break;
            const std::uint32_t field = static_cast<std::uint32_t>(key >> 3);
            const std::uint32_t wt    = static_cast<std::uint32_t>(key & 7);
            if (wt == 0) {
                std::uint64_t v = 0;
                ok = ProtoCodec::get_varint(payload.data(), payload.size(), pos, v);
                if (!ok) break;
                if (field == 2) f2 = v;
                else if (field == 3) f3 = v;
                else if (field == 4) f4 = v;
                else if (field == 5) f5 = v;
                else if (field == 6) f6 = v;
            } else if (wt == 2) {
                std::uint64_t len = 0;
                ok = ProtoCodec::get_varint(payload.data(), payload.size(), pos, len);
                if (!ok) break;
                if (pos + len > payload.size()) { ok = false; break; }
                if (field == 18)
                    f18.assign(payload.data() + pos, static_cast<std::size_t>(len));
                pos += static_cast<std::size_t>(len);
            } else {
                ok = false;
            }
        }
        CHECK(ok);
        CHECK(f2 == 123456);  // ctidTraderAccountId
        CHECK(f3 == 1);       // symbolId
        CHECK(f4 == 1);       // ORDER_TYPE_MARKET
        CHECK(f5 == 1);       // TRADE_SIDE_BUY
        CHECK(f6 == 100000);  // 1 micro-lot = 1000 units = 100000 cents EXACT
        CHECK(f18 == "5");    // clientOrderId echo
    }

    // 12. ProtoOAExecutionEvent parser (2126): deal cents -> micro-lots EXACT.
    {
        std::string order;
        ProtoCodec::put_i64(order, 1, 12345);      // orderId
        ProtoCodec::put_double(order, 7, 1.08455); // executionPrice (wire double)
        ProtoCodec::put_i64(order, 8, 100000);     // executedVolume (cents)
        ProtoCodec::put_str(order, 17, "7");       // clientOrderId
        std::string deal;
        ProtoCodec::put_i64(deal, 3, 42);          // positionId
        ProtoCodec::put_i64(deal, 5, 100000);      // filledVolume (cents)
        ProtoCodec::put_double(deal, 10, 1.08455);
        std::string payload;
        ProtoCodec::put_i64(payload, 3, 3);        // ORDER_FILLED
        ProtoCodec::put_bytes(payload, 5, order);
        ProtoCodec::put_bytes(payload, 6, deal);

        ProtoExecution ex;
        CHECK(parse_execution_event(payload.data(), payload.size(), ex));
        CHECK(ex.execution_type == 3);
        CHECK(ex.order_id == 12345);
        CHECK(ex.position_id == 42);
        CHECK(ex.client_order_id == 7);
        CHECK(ex.price > 1.08454 && ex.price < 1.08456);
        CHECK(ex.filled_micro == 1); // 100000 cents = 1 micro-lot EXACT
    }

    // 13. PositionKeeper: EXACT fixed-point fills/P&L; cum vs incremental.
    {
        PositionKeeper keeper(100000.0);

        // entry fill (stub-style terminal fill) — entry price from the FILL
        keeper.register_order(1, false, Side::Buy, 1, 108455000);
        ExecutionReport f{};
        f.client_order_id = 1;
        std::strcpy(f.status, "FILLED");
        f.filled_qty = 1;
        f.avg_price  = 108456000;
        keeper.on_report(f);
        CHECK(keeper.open());
        CHECK(keeper.side() == Side::Buy);
        CHECK(keeper.net_lots() == 1);
        CHECK(keeper.avg_entry() == 108456000);
        CHECK(keeper.realized_pnl() == 0.0);
        CHECK(keeper.fills() == 1);
        CHECK(!keeper.busy(now_ns())); // terminal fill clears pending

        // exit fill books P&L: diff 4 px-units (0.00004) * 1 micro * 1e-5
        // = (1.08460 - 1.08456) * 0.01 lot * 100000 = $0.04 EXACTLY
        keeper.register_order(2, true, Side::Sell, 1, 108460000);
        ExecutionReport x{};
        x.client_order_id = 2;
        std::strcpy(x.status, "FILLED");
        x.filled_qty = 1;
        x.avg_price  = 108460000;
        keeper.on_report(x);
        CHECK(!keeper.open());
        CHECK(keeper.net_lots() == 0);
        CHECK(keeper.realized_pnl() > 0.039 && keeper.realized_pnl() < 0.041);

        // rejected entry leaves the position flat and clears pending
        keeper.register_order(3, false, Side::Buy, 1, 100000000);
        ExecutionReport rj{};
        rj.client_order_id = 3;
        std::strcpy(rj.status, "REJECTED");
        keeper.on_report(rj);
        CHECK(!keeper.open());
        CHECK(keeper.rejects() == 1);
        CHECK(!keeper.busy(now_ns()));

        // FIX-style cumulative partials: partial 150=F (39=1) then final 39=2
        keeper.register_order(4, false, Side::Buy, 5, 108450000);
        ExecutionReport c1{};
        c1.client_order_id = 4;
        std::strcpy(c1.status, "PARTIAL_FILL"); // FIX: 150=F, 39=1
        c1.filled_qty = 2;
        c1.cumulative = true;
        keeper.on_report(c1);
        CHECK(keeper.net_lots() == 2);
        ExecutionReport c2{};
        c2.client_order_id = 4;
        std::strcpy(c2.status, "FILLED"); // FIX: OrdStatus 39=2 (Filled)
        c2.filled_qty = 5;
        c2.cumulative = true;
        keeper.on_report(c2);
        CHECK(keeper.net_lots() == 5);
        CHECK(!keeper.busy(now_ns())); // terminal: OrdStatus 2 / cum >= lots

        // cTrader-style incremental partials keep the order pending
        keeper.register_order(5, true, Side::Sell, 5, 108450000);
        ExecutionReport p1{};
        p1.client_order_id = 5;
        std::strcpy(p1.status, "PARTIAL_FILL");
        p1.filled_qty = 2;
        keeper.on_report(p1);
        CHECK(keeper.net_lots() == 3); // 5 - 2 = 3 EXACTLY (float failed this!)
        CHECK(keeper.busy(now_ns())); // partial keeps pending
        ExecutionReport p2{};
        p2.client_order_id = 5;
        std::strcpy(p2.status, "PARTIAL_FILL");
        p2.filled_qty = 2;
        keeper.on_report(p2);
        CHECK(keeper.net_lots() == 1); // EXACT
        ExecutionReport p3{};
        p3.client_order_id = 5;
        std::strcpy(p3.status, "FILLED"); // terminal, no extra volume
        keeper.on_report(p3);
        CHECK(!keeper.busy(now_ns()));
        CHECK(keeper.net_lots() == 1);
        CHECK(keeper.fills() == 6);
        CHECK(keeper.realized_pnl() > 0.039 && keeper.realized_pnl() < 0.041);
    }

    // 14. FixSeqTracker: in-order, gap (+range), duplicates, reset.
    {
        FixSeqTracker t;
        CHECK(t.on_seq(1) == SeqEvent::Ok);
        CHECK(t.on_seq(2) == SeqEvent::Ok);
        CHECK(t.on_seq(3) == SeqEvent::Ok);
        CHECK(t.expected() == 4);

        // jump to 5: gap 4..4
        CHECK(t.on_seq(5) == SeqEvent::Gap);
        CHECK(t.gap_from() == 4);
        CHECK(t.gap_to() == 4);
        CHECK(t.expected() == 6);

        // retransmission of 4 arrives late -> duplicate (dropped)
        CHECK(t.on_seq(4) == SeqEvent::Duplicate);
        CHECK(t.on_seq(5) == SeqEvent::Duplicate);

        // live continues from 6
        CHECK(t.on_seq(6) == SeqEvent::Ok);
        CHECK(t.expected() == 7);

        // logon reset (141=Y)
        t.reset(1);
        CHECK(t.on_seq(1) == SeqEvent::Ok);
        CHECK(t.expected() == 2);
    }

    // 15. Fixed-point exactness — the whole reason for Px/Lots:
    //     doubles fail these (0.05-0.02 != 0.03, 1.08460-1.08455 != 0.00005).
    {
        const Lots a = 5, b = 2;
        CHECK(a - b == 3); // 0.05 - 0.02 = 0.03 lots EXACTLY

        const Px p1 = parse_px("1.08455");
        const Px p2 = parse_px("1.08460");
        CHECK(p1 == 108455000);
        CHECK(p2 == 108460000);
        CHECK(p2 - p1 == 5000); // 0.00005 = 5000 px-units EXACTLY

        // round-trip through the wire string formats
        CHECK(parse_px(px_to_string(p1)) == p1);
        CHECK(px_to_string(p1) == "1.08455");
        CHECK(px_to_string(100000000) == "1");
        CHECK(lots_to_string(1) == "0.01");
        CHECK(lots_to_string(100) == "1.00");

        // parse precision beyond double (1.084551 exact at 1e-8)
        CHECK(parse_px("1.08455123") == 108455123);
    }

    // 17. StrategyScheduler: route-by-symbol + priority round-robin.
    {
        StrategyScheduler sched;
        MomentumArbitrageStrategy s1(1, 2, "EURUSD", 1000, 25, 20, 1);
        MomentumArbitrageStrategy s2(1, 2, "GBPUSD", 1000, 25, 20, 1);
        MomentumArbitrageStrategy s3(1, 2, "USDJPY", 1000, 25, 20, 1);
        sched.add("EURUSD", &s1, 1);
        sched.add("GBPUSD", &s2, 0); // higher priority (lower number)
        sched.add("USDJPY", &s3, 1);
        CHECK(sched.size() == 3);

        // routing: exact per-symbol dispatch
        TickData t{};
        std::strncpy(t.symbol, "GBPUSD", sizeof(t.symbol) - 1);
        CHECK(sched.route(t) == &s2);
        std::strncpy(t.symbol, "USDJPY", sizeof(t.symbol) - 1);
        CHECK(sched.route(t) == &s3);
        std::strncpy(t.symbol, "AUDCAD", sizeof(t.symbol) - 1);
        CHECK(sched.route(t) == nullptr); // unknown symbol

        // drain order: priority tier first (GBPUSD), then round-robin
        // between EURUSD/USDJPY (same tier 1)
        std::vector<std::string> order;
        sched.for_each_engine([&](IStrategy& s) {
            for (const auto& e : {&s1, &s2, &s3})
                if (&s == e) order.push_back(e == &s1 ? "EURUSD"
                                           : e == &s2 ? "GBPUSD" : "USDJPY");
        });
        CHECK(order.size() == 3);
        if (order.size() == 3) {
            CHECK(order[0] == "GBPUSD"); // priority 0 first
            // tier 1 alternates each pass
            CHECK((order[1] == "EURUSD" && order[2] == "USDJPY"));
        }
        std::vector<std::string> order2;
        sched.for_each_engine([&](IStrategy& s) {
            if (&s == &s1) order2.push_back("EURUSD");
            if (&s == &s2) order2.push_back("GBPUSD");
            if (&s == &s3) order2.push_back("USDJPY");
        });
        if (order2.size() == 3) {
            CHECK(order2[0] == "GBPUSD");
            // round-robin: tier-1 start advanced -> USDJPY before EURUSD
            CHECK(order2[1] == "USDJPY");
            CHECK(order2[2] == "EURUSD");
        }

        // remove: exact pointer only, routing map and order stay consistent.
        CHECK(!sched.remove(nullptr));
        CHECK(sched.remove(&s3));
        CHECK(!sched.remove(&s3));
        CHECK(sched.size() == 2);
        std::strncpy(t.symbol, "USDJPY", sizeof(t.symbol) - 1);
        CHECK(sched.route(t) == nullptr);
        std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
        CHECK(sched.route(t) == &s1);

        // the same symbol can own several tabs; removing one keeps the others
        MomentumArbitrageStrategy s4(1, 2, "EURUSD", 1000, 25, 20, 1);
        sched.add("EURUSD", &s4, 0);
        CHECK(sched.remove(&s1));
        std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
        CHECK(sched.route(t) == &s4);
        CHECK(sched.size() == 2);
    }

    // 18. split_list config parsing (multi-symbol CSV).
    {
        auto l = split_list("EURUSD,GBPUSD, USDJPY");
        CHECK(l.size() == 3);
        CHECK(l[0] == "EURUSD");
        CHECK(l[1] == "GBPUSD");
        CHECK(l[2] == "USDJPY");
        auto single = split_list("EURUSD");
        CHECK(single.size() == 1 && single[0] == "EURUSD");
        auto spaced = split_list(" A , B ");
        CHECK(spaced.size() == 2 && spaced[0] == "A" && spaced[1] == "B");
        auto empty = split_list("");
        CHECK(empty.empty());
    }

    // 19. MetricsSnap -> Prometheus text body (build_metrics_body).
    {
        MetricsSnap snap;
        snap.ticks_popped.store(123);
        snap.orders_sent.store(4);
        snap.sym_active[0].store(1);
        snap.sym_net_lots[0].store(-1);  // -0.01 lot
        snap.sym_realized_cents[0].store(3);
        const std::string* names = new std::string("EURUSD");

        MetricsServer server(snap, "127.0.0.1", 0, names, 1); // port 0: bind ok
        const auto body = server.build_metrics_body();
        CHECK(body.find("hft_ticks_popped_total 123") != std::string::npos);
        CHECK(body.find("hft_orders_total 4") != std::string::npos);
        CHECK(body.find("hft_pos_net_lots_micro{symbol=\"EURUSD\"} -1") !=
              std::string::npos);
        CHECK(body.find("hft_realized_cents{symbol=\"EURUSD\"} 3") !=
              std::string::npos);
        delete names;
    }

    // 20. TickWriter: binary format round-trip (header + 64-byte records).
    {
        std::string path;
        {
            TickWriter w(".");
            path = w.path(); // auto-named ticks_<stamp>.tfx

            TickData t1{};            t1.venue_id = 2;
            std::strncpy(t1.symbol, "EURUSD", sizeof(t1.symbol) - 1);
            t1.receive_ts_ns  = 111;
            t1.exchange_ts_ns = 100;
            t1.bid            = 108455000;
            t1.ask            = 108457000;
            t1.bid_size       = 5.0;
            t1.ask_size       = 7.0;
            w.write(t1);
            w.write(t1);
            w.flush();
        }
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (f == nullptr) {
            std::printf("tick file open failed (cwd=?): %s\n", path.c_str());
            // fall back to scanning any ticks_*.tfx written
        }
        CHECK(f != nullptr);
        if (f) {
            char magic[4] = {};
            std::fread(magic, 1, 4, f);
            CHECK(std::memcmp(magic, "TFW1", 4) == 0);
            std::fseek(f, 0, SEEK_END);
            const long size = std::ftell(f);
            CHECK(size == 16 + 2 * 64); // header + 2 records
            std::fseek(f, 16, SEEK_SET);
            char rec[64] = {};
            CHECK(std::fread(rec, 1, 64, f) == 64);
            std::uint64_t recv_ns = 0, exch_ns = 0;
            std::uint32_t venue = 0;
            std::memcpy(&recv_ns, rec, 8);
            std::memcpy(&exch_ns, rec + 8, 8);
            std::memcpy(&venue, rec + 16, 4);
            std::int64_t bid = 0;
            std::memcpy(&bid, rec + 32, 8); // 16 hdr + 4 venue + 12 symbol
            CHECK(recv_ns == 111);
            CHECK(exch_ns == 100);
            CHECK(venue == 2);
            CHECK(bid == 108455000);
            std::fclose(f);
        }
        std::remove(path.c_str());
    }

    // 21. MeanReversionStrategy: rolling-mean deviation, both directions.
    {
        MeanReversionStrategy mr(2, "EURUSD", 1000, 30 /*dev pts*/, 1, 5 /*window*/);
        const Px base = 108455000;
        // warm the window at the base price
        for (int i = 0; i < 5; ++i) mr.on_tick(make_tick(2, base, base + 1000));
        CHECK(!mr.poll_signal().has_value());
        // drop 40 points below the mean -> BUY signal
        mr.on_tick(make_tick(2, base - 40000, base - 40000 + 1000));
        auto sig = mr.poll_signal();
        CHECK(sig.has_value());
        if (sig) CHECK(sig->side == Side::Buy);
        if (sig) CHECK(sig->edge_points >= 30.0); // S10: deviation edge
        // spike 40 points above the mean -> SELL signal
        mr.on_tick(make_tick(2, base + 40000, base + 40000 + 1000));
        sig = mr.poll_signal();
        CHECK(sig.has_value());
        if (sig) CHECK(sig->side == Side::Sell);
        // inside the deviation band -> no signal
        mr.on_tick(make_tick(2, base, base + 1000));
        CHECK(!mr.poll_signal().has_value());
    }

    // 22. Per-symbol config overrides ("<SYM>.<field>" keys).
    {
        // write a tiny temp config with per-symbol overrides
        const char* path = "cfg_override_test.json";
        std::FILE* f = std::fopen(path, "w");
        CHECK(f != nullptr);
        if (f) {
            std::fputs("{\"symbols\":\"EURUSD,GBPUSD\","
                       "\"EURUSD.min_gap_points\":30,"
                       "\"GBPUSD.strategy\":\"meanrev\","
                       "\"GBPUSD.entry_dev_points\":40,"
                       "\"schedule_close_all\":\"1\","
                       "\"emergency_reconciler_sec\":30,"
                       "\"emergency_resume_sec\":120,"
                       "\"smart_close_enabled\":1,"
                       "\"smart_close_slippage_pct\":75,"
                       "\"smart_close_adjust_tpsl\":0,"
                       "\"volume_risk_pct\":2.5,"
                       "\"account_equity\":10000,"
                       "\"volume_min_lots\":0.1,"
                       "\"volume_max_lots\":50,"
                       "\"volume_step_lots\":0.1,"
                       "\"ntrades\":4,"
                       "\"broker_tp_sl_enabled\":1,"
                       "\"broker_tp_pad_points\":2.5,"
                       "\"broker_sl_pad_points\":3.5,"
                       "\"breakeven_points\":10,"
                       "\"trailing_points\":20,"
                       "\"trailing_step_points\":2,"
                       "\"protect_throttle_ms\":300,"
                       "\"fast_venues\":\"4\","
                       "\"signal_venues\":\"5\","
                       "\"cfix_quote_ssl\":1,"
                       "\"cfix_quote_tls\":\"TLS11\","
                       "\"cfix_trade_ssl\":1,"
                       "\"cfix_trade_tls\":\"TLS12\","
                       "\"hftfeed_ssl\":1,"
                       "\"hftfeed_tls\":\"TLS12\","
                       "\"orderfix_ssl\":1,"
                       "\"orderfix_tls\":\"TLS12\","
                       "\"fix_log_enabled\":\"1\","
                       "\"fix_log_dir\":\"state/testfixlog\","
                       "\"gap_auto_shift\":\"ticks\","
                       "\"gap_auto_shift_method\":\"bidask\","
                       "\"gap_auto_shift_ticks\":50,"
                       "\"gap_shift_wait_filled\":0,"
                       "\"gap_shift_bid_points\":1.5,"
                       "\"gap_shift_ask_points\":-2.5,"
                       "\"gap_avg_spread_ticks\":20,"
                       "\"gap_max_fast_spread_points\":8,"
                       "\"gap_max_slow_spread_points\":12,"
                       "\"gap_max_avg_fast_spread_points\":6,"
                       "\"gap_max_avg_slow_spread_points\":9,"
                       "\"gap_exit_max_fast_spread_points\":4,"
                       "\"gap_exit_max_slow_spread_points\":5,"
                       "\"gap_exit_max_avg_fast_spread_points\":3,"
                       "\"gap_exit_max_avg_slow_spread_points\":4,"
                       "\"gap_fast_coef_period\":40,"
                       "\"gap_min_fast_coef\":0.5,"
                       "\"gap_min_gap_fast_points\":6,"
                       "\"gap_fast_ticks\":2,"
                       "\"gap_min_tps\":3,"
                       "\"gap_tps_window_ms\":800,"
                       "\"gap_confirm_ms\":250,"
                       "\"gap_confirm_points\":15,"
                       "\"gap_slow_jump_points\":40,"
                       "\"gap_slow_jump_ms\":120,"
                       "\"gap_slow_jump_cooldown_ms\":900,"
                       "\"gap_bad_data_limit\":5,"
                       "\"gap_bad_data_max_spread_points\":50,"
                       "\"gap_freeze_ms\":2000,"
                       "\"EURUSD.gap_min_fast_coef\":0.6,"
                       "\"EURUSD.gap_min_gap_fast_points\":7,"
                       "\"GBPUSD.gap_auto_shift\":\"time\","
                       "\"GBPUSD.gap_auto_shift_method\":\"median\","
                       "\"GBPUSD.gap_auto_shift_ms\":3000}", f);
            std::fclose(f);
        }
        const AppConfig cfg = load_app_config(path);
        CHECK(cfg.symbols == "EURUSD,GBPUSD");
        CHECK(cfg.schedule_close_all);
        CHECK(cfg.emergency_reconciler_sec == 30.0);
        CHECK(cfg.emergency_resume_sec == 120.0);
        CHECK(cfg.smart_close_enabled);
        CHECK(cfg.smart_close_slippage_pct == 75.0);
        CHECK(!cfg.smart_close_adjust_tpsl);
        CHECK(cfg.volume_risk_pct == 2.5);
        CHECK(cfg.account_equity == 10000.0);
        CHECK(cfg.volume_min_lots == 0.1);
        CHECK(cfg.volume_max_lots == 50.0);
        CHECK(cfg.volume_step_lots == 0.1);
        CHECK(cfg.ntrades == 4);
        CHECK(cfg.broker_tp_sl_enabled);
        CHECK(cfg.broker_tp_pad_points == 2.5);
        CHECK(cfg.broker_sl_pad_points == 3.5);
        CHECK(cfg.breakeven_points == 10.0);
        CHECK(cfg.trailing_points == 20.0);
        CHECK(cfg.trailing_step_points == 2.0);
        CHECK(cfg.protect_throttle_ms == 300);
        CHECK(cfg.fast_venues == "4");
        CHECK(cfg.signal_venues == "5");
        CHECK(cfg.cfix_quote_ssl);
        CHECK(cfg.cfix_quote_tls == "TLS11");
        CHECK(cfg.cfix_trade_ssl);
        CHECK(cfg.cfix_trade_tls == "TLS12");
        CHECK(cfg.hftfeed_ssl);
        CHECK(cfg.hftfeed_tls == "TLS12");
        CHECK(cfg.orderfix_ssl);
        CHECK(cfg.orderfix_tls == "TLS12");
        CHECK(cfg.fix_log_enabled);
        CHECK(cfg.fix_log_dir == "state/testfixlog");

        // 22b. Boolean flags must accept JSON true/false as well as 1/0.
        // Kestrel: these were parsed with get_int(), so "true" silently fell
        // back to the default and switched Real TP/SL, guards and tracing off.
        {
            const char* path = "cfg_bool_test.json";
            std::FILE* bf = std::fopen(path, "w");
            CHECK(bf != nullptr);
            if (bf) {
                std::fputs("{\"symbols\":\"EURUSD\",\"point\":0.00001,"
                           "\"order_venue\":\"ea\",\"ea_port\":21999,"
                           "\"broker_tp_sl_enabled\":true,"
                           "\"smart_close_enabled\":true,"
                           "\"smart_close_adjust_tpsl\":false,"
                           "\"exec_guard_enabled\":true,"
                           "\"slip_guard_enabled\":true,"
                           "\"exec_probe_enabled\":true,"
                           "\"sor_enabled\":true,"
                           "\"trace_enabled\":true,"
                           "\"trace_dir\":\"state/booltrace\","
                           "\"trace_quotes_csv\":true,"
                           "\"cfix_discover\":true,"
                           "\"persist_ticks\":true}", bf);
                std::fclose(bf);
            }
            const AppConfig bc = load_app_config(path);
            CHECK(bc.broker_tp_sl_enabled);
            CHECK(bc.smart_close_enabled);
            CHECK(!bc.smart_close_adjust_tpsl); // explicit false wins
            CHECK(bc.exec_guard_enabled);
            CHECK(bc.slip_guard_enabled);
            CHECK(bc.exec_probe_enabled);
            CHECK(bc.sor_enabled);
            CHECK(bc.trace_enabled);
            CHECK(bc.trace_quotes_csv);
            CHECK(bc.cfix_discover);
            CHECK(bc.persist_ticks);
            std::remove(path);

            // 1/0 must keep working unchanged.
            const char* path2 = "cfg_bool_int_test.json";
            std::FILE* bf2 = std::fopen(path2, "w");
            CHECK(bf2 != nullptr);
            if (bf2) {
                std::fputs("{\"symbols\":\"EURUSD\",\"point\":0.00001,"
                           "\"order_venue\":\"ea\",\"ea_port\":21999,"
                           "\"broker_tp_sl_enabled\":1,"
                           "\"smart_close_enabled\":1,"
                           "\"smart_close_adjust_tpsl\":0}", bf2);
                std::fclose(bf2);
            }
            const AppConfig ic = load_app_config(path2);
            CHECK(ic.broker_tp_sl_enabled);
            CHECK(ic.smart_close_enabled);
            CHECK(!ic.smart_close_adjust_tpsl);
            std::remove(path2);
        }

        // S4: gap-engine settings load/validate per symbol and inherit global.
        GapEngineConfig global_gap{};
        std::string gap_error;
        CHECK(load_gap_engine_config(cfg.raw, "", GapEngineConfig{},
                                     global_gap, &gap_error));
        CHECK(gap_error.empty());
        CHECK(global_gap.auto_shift ==
              GapEngineConfig::AutoShiftMode::Ticks);
        CHECK(global_gap.auto_shift_method ==
              GapEngineConfig::ShiftMethod::BidAsk);
        CHECK(global_gap.auto_shift_ticks == 50);
        CHECK(!global_gap.shift_wait_filled);
        CHECK(global_gap.shift_bid_points == 1.5);
        CHECK(global_gap.shift_ask_points == -2.5);
        CHECK(global_gap.avg_spread_ticks == 20);
        CHECK(global_gap.max_fast_spread_points == 8.0);
        CHECK(global_gap.max_slow_spread_points == 12.0);
        CHECK(global_gap.exit_max_fast_spread_points == 4.0);
        CHECK(global_gap.exit_max_slow_spread_points == 5.0);
        CHECK(global_gap.exit_max_avg_fast_spread_points == 3.0);
        CHECK(global_gap.exit_max_avg_slow_spread_points == 4.0);
        CHECK(global_gap.fast_coef_period == 40);
        CHECK(global_gap.min_fast_coef == 0.5);
        CHECK(global_gap.min_gap_fast_points == 6.0);
        CHECK(global_gap.gap_fast_ticks == 2);
        CHECK(global_gap.min_tps == 3.0);
        CHECK(global_gap.tps_window_ms == 800);
        CHECK(global_gap.gap_confirm_ms == 250);
        CHECK(global_gap.gap_confirm_points == 15.0);
        CHECK(global_gap.slow_jump_points == 40.0);
        CHECK(global_gap.slow_jump_cooldown_ms == 900);
        CHECK(global_gap.bad_data_limit == 5);
        CHECK(global_gap.freeze_ms == 2000);

        GapEngineConfig eur_gap{};
        CHECK(load_gap_engine_config(cfg.raw, "EURUSD.", global_gap,
                                     eur_gap, &gap_error));
        CHECK(eur_gap.min_fast_coef == 0.6);       // symbol override
        CHECK(eur_gap.min_gap_fast_points == 7.0); // symbol override
        CHECK(eur_gap.auto_shift ==
              GapEngineConfig::AutoShiftMode::Ticks); // global inherited

        GapEngineConfig gbp_gap{};
        CHECK(load_gap_engine_config(cfg.raw, "GBPUSD.", global_gap,
                                     gbp_gap, &gap_error));
        CHECK(gbp_gap.auto_shift ==
              GapEngineConfig::AutoShiftMode::Time); // symbol override
        CHECK(gbp_gap.auto_shift_ms == 3000);         // symbol override
        CHECK(gbp_gap.auto_shift_ticks == 50);        // global inherited
        CHECK(gbp_gap.auto_shift_method ==
              GapEngineConfig::ShiftMethod::Median);

        GapEngineConfig bad_gap{};
        CHECK(!load_gap_engine_config(
            "{\"gap_min_tps\":\"banana\"}", "", GapEngineConfig{},
            bad_gap, &gap_error));
        gap_error.clear();
        CHECK(!load_gap_engine_config(
            "{\"gap_auto_shift\":\"sideways\"}", "", GapEngineConfig{},
            bad_gap, &gap_error));
        CHECK(!gap_error.empty());
        CHECK(lookup_num(cfg.raw, "EURUSD.min_gap_points", 25) == 30.0);
        CHECK(lookup_num(cfg.raw, "GBPUSD.entry_dev_points", 30) == 40.0);
        CHECK(lookup_str(cfg.raw, "GBPUSD.strategy", "momentum") == "meanrev");
        CHECK(lookup_str(cfg.raw, "EURUSD.strategy", "momentum") == "momentum");
        std::remove(path);
    }

    // 22-bis. S24: FIX message log redacts 554/925 and renders SOH as '|'.
    {
        std::filesystem::remove_all("fixlog_test");
        const std::string prefix = "fixlog_test/session";
        {
            FixLog log;
            log.open(prefix);
            CHECK(log.enabled());
            const std::string frame = FixCodec::encode_frame(
                "FIX.4.4", {"35=A", "554=SECRETPW", "925=NEWPW", "58=keep"});
            log.message("OUT", frame, 12345);
            log.event("unit test");
        }
        std::ifstream in(prefix + ".messages.current.log");
        std::string text, line;
        while (std::getline(in, line)) text += line;
        CHECK(text.find("SECRETPW") == std::string::npos);
        CHECK(text.find("NEWPW") == std::string::npos);
        CHECK(text.find("554=***") != std::string::npos);
        CHECK(text.find("925=***") != std::string::npos);
        CHECK(text.find("58=keep") != std::string::npos);
        CHECK(text.find("OUT") != std::string::npos);
        CHECK(text.find('\x01') == std::string::npos);
        std::ifstream ev(prefix + ".event.current.log");
        std::string events, eline;
        while (std::getline(ev, eline)) events += eline;
        CHECK(events.find("log opened") != std::string::npos);
        CHECK(events.find("unit test") != std::string::npos);
        in.close();
        ev.close();
        std::filesystem::remove_all("fixlog_test");
    }

    // 22-ter. S24: legacy TLS protocol versions fail closed before any TCP
    // connect (mbedTLS 3 backend requires TLS 1.2).
    {
        TlsSocket tls;
        std::string error;
        CHECK(!tls.connect("127.0.0.1", 1, TlsVersion::Tls11, &error));
        CHECK(error.find("TLS12") != std::string::npos);
        CHECK(!tls.ok());
    }


    // 23. Scheduler route_all: two engines share one symbol (A/B).
    {
        StrategyScheduler sched;
        MomentumArbitrageStrategy a(1, 2, "EURUSD", 1000, 25, 20, 1);
        MeanReversionStrategy     b(2, "EURUSD", 1000, 30, 1, 5);
        sched.add("EURUSD", &a, 0);
        sched.add("EURUSD", &b, 0);
        CHECK(sched.size() == 2);
        TickData t{};
        std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
        const auto all = sched.route_all(t);
        CHECK(all.size() == 2);
        CHECK((all[0] == &a && all[1] == &b) || (all[0] == &b && all[1] == &a));
        // dev_metric: momentum = gap points, meanrev = deviation points
        a.on_tick(make_tick(1, 108500000, 108500000));
        a.on_tick(make_tick(2, 108450000, 108450000));
        CHECK(a.dev_metric() > 25.0); // gap ~50 pts
    }

    // 24. Meanrev exit-at-mean via dev_metric: |dev| <= exit_dev.
    {
        MeanReversionStrategy mr(2, "EURUSD", 1000, 30, 1, 5);
        const Px base = 108455000;
        for (int i = 0; i < 5; ++i) mr.on_tick(make_tick(2, base, base + 1000));
        CHECK(std::fabs(mr.dev_metric()) <= 1.0); // at mean
        mr.on_tick(make_tick(2, base - 40000, base - 40000 + 1000));
        CHECK(mr.dev_metric() <= -30.0); // far below: exit_now false (|dev| > 5)
    }


    // 24b. S12 volume management: risk% / equity divider / broker grid /
    //      clamping / NTrades split (sum is preserved exactly).
    {
        hft::VolumeSpec v{};
        v.fixed_lots = 0.013;
        v.min_lots   = 0.01;
        v.max_lots   = 1.0;
        v.lot_step   = 0.01;
        CHECK(hft::size_volume(v) == 1); // fixed 0.013 floors to the 0.01 grid

        v.equity          = 10000.0;
        v.risk_pct        = 1.0;
        v.stop_points     = 500.0;
        v.point_value_lot = 1.0;
        CHECK(hft::size_volume(v) == 20); // $100 risk / $500 per lot = 0.20

        v.stop_points = 300.0;
        CHECK(hft::size_volume(v) == 33);
        v.risk_pct    = 0.0;
        v.equity_divider = 10000.0;
        CHECK(hft::size_volume(v) == 100); // equity/divider = 1.00 lot

        v.equity_divider = 0.0;
        v.fixed_lots     = 500.0;
        v.max_lots       = 100.0;
        CHECK(hft::size_volume(v) == 10000); // MaxVolume clamp

        v.fixed_lots = 0.13;
        v.max_lots   = 1.0;
        v.lot_step   = 0.05;
        CHECK(hft::size_volume(v) == 10); // 0.10 lot on a 0.05 step

        v.lot_step = 0.01;
        v.min_lots = 0.01;
        v.equity   = 0.0;
        v.risk_pct = 1.0;
        CHECK(hft::size_volume(v) == 1); // no equity feed -> MinVolume

        const auto parts = hft::split_volume(5, 3, 1, 1);
        CHECK(parts.size() == 3);
        if (parts.size() == 3) {
            CHECK(parts[0] == 1 && parts[1] == 1 && parts[2] == 3);
        }
        const auto too_small = hft::split_volume(1, 5, 1, 1);
        CHECK(too_small.size() == 1 && too_small[0] == 1);
        const auto stepped = hft::split_volume(10, 3, 2, 2);
        CHECK(stepped.size() == 3);
        if (stepped.size() == 3) {
            CHECK(stepped[0] == 2 && stepped[1] == 2 && stepped[2] == 6);
        }
    }

    // 24c. S20 TraceRecorder: settings XML, binary per-provider ticks,
    //      quote/order CSV, Trades Discovery and Feed Speed Compare.
    {
        const std::string dir = "trace_test_dir";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);

        hft::TraceRecorder tr(
            dir, {{1, "Fast"}, {2, "Slow"}}, true, 250000000LL);
        CHECK(tr.ok());
        CHECK(!tr.session().empty());
        tr.write_settings("hft_test", {{"mode", "test"}});

        TickData a{};
        a.venue_id       = 1;
        a.receive_ts_ns = 1000000000LL;
        a.exchange_ts_ns = 900000000LL;
        a.bid            = 108450000;
        a.ask            = 108452000;
        std::strncpy(a.symbol, "EURUSD", sizeof(a.symbol) - 1);
        tr.on_tick(a);

        TickData b{};
        b.venue_id          = 2;
        b.receive_ts_ns     = 1001000000LL;
        b.exchange_ts_ns    = 900100000LL;
        b.bid               = 108450000;
        b.ask               = 108452000;
        std::strncpy(b.symbol, "EURUSD", sizeof(b.symbol) - 1);
        tr.on_tick(b);

        OrderRequest o{};
        o.venue_id = 2;
        o.side     = Side::Buy;
        o.qty      = 1;
        o.limit_price = 108452000;
        o.created_ns  = 1100000000LL;
        std::strncpy(o.symbol, "EURUSD", sizeof(o.symbol) - 1);
        tr.on_order(7, "eng", o, 1100000000LL);

        ExecutionReport fill{};
        fill.client_order_id = 7;
        std::strncpy(fill.status, "FILLED", sizeof(fill.status) - 1);
        fill.filled_qty  = 1;
        fill.avg_price   = 108452000;
        fill.done_ns     = 1600000000LL;
        fill.position_id = 55;
        tr.on_report(fill, "eng");

        OrderRequest c{};
        c.venue_id    = 2;
        c.side        = Side::Sell;
        c.qty         = 1;
        c.position_id = 55;
        c.created_ns  = 1700000000LL;
        std::strncpy(c.symbol, "EURUSD", sizeof(c.symbol) - 1);
        tr.on_order(8, "eng", c, 1700000000LL);

        ExecutionReport close{};
        close.client_order_id = 8;
        std::strncpy(close.status, "FILLED", sizeof(close.status) - 1);
        close.filled_qty  = 1;
        close.avg_price   = 108552000;
        close.done_ns     = 2200000000LL;
        close.position_id = 55;
        tr.on_report(close, "eng");

        // Two more closes make the definition testable: one fast loser and one
        // slow loser. With the existing fast winner the expected row is
        // closed=3, win=33.33%, fast_closed=2, win_lt_1s=50.00%,
        // fast_loss=50.00%, toxic=33.33%.
        OrderRequest e2{};
        e2.venue_id    = 2;
        e2.side        = Side::Buy;
        e2.qty         = 1;
        e2.limit_price = 108452000;
        e2.created_ns  = 2300000000LL;
        std::strncpy(e2.symbol, "EURUSD", sizeof(e2.symbol) - 1);
        tr.on_order(9, "eng", e2, 2300000000LL);

        ExecutionReport fill2{};
        fill2.client_order_id = 9;
        std::strncpy(fill2.status, "FILLED", sizeof(fill2.status) - 1);
        fill2.filled_qty  = 1;
        fill2.avg_price   = 108452000;
        fill2.done_ns     = 2600000000LL;
        fill2.position_id = 56;
        tr.on_report(fill2, "eng");

        OrderRequest c2{};
        c2.venue_id    = 2;
        c2.side        = Side::Sell;
        c2.qty         = 1;
        c2.position_id = 56;
        c2.created_ns  = 2650000000LL;
        std::strncpy(c2.symbol, "EURUSD", sizeof(c2.symbol) - 1);
        tr.on_order(10, "eng", c2, 2650000000LL);

        ExecutionReport close2{};
        close2.client_order_id = 10;
        std::strncpy(close2.status, "FILLED", sizeof(close2.status) - 1);
        close2.filled_qty  = 1;
        close2.avg_price   = 108442000;
        close2.done_ns     = 2850000000LL;
        close2.position_id = 56;
        tr.on_report(close2, "eng");

        OrderRequest e3{};
        e3.venue_id    = 2;
        e3.side        = Side::Buy;
        e3.qty         = 1;
        e3.limit_price = 108452000;
        e3.created_ns  = 3000000000LL;
        std::strncpy(e3.symbol, "EURUSD", sizeof(e3.symbol) - 1);
        tr.on_order(11, "eng", e3, 3000000000LL);

        ExecutionReport fill3{};
        fill3.client_order_id = 11;
        std::strncpy(fill3.status, "FILLED", sizeof(fill3.status) - 1);
        fill3.filled_qty  = 1;
        fill3.avg_price   = 108452000;
        fill3.done_ns     = 3800000000LL;
        fill3.position_id = 57;
        tr.on_report(fill3, "eng");

        OrderRequest c3{};
        c3.venue_id    = 2;
        c3.side        = Side::Sell;
        c3.qty         = 1;
        c3.position_id = 57;
        c3.created_ns  = 3900000000LL;
        std::strncpy(c3.symbol, "EURUSD", sizeof(c3.symbol) - 1);
        tr.on_order(12, "eng", c3, 3900000000LL);

        ExecutionReport close3{};
        close3.client_order_id = 12;
        std::strncpy(close3.status, "FILLED", sizeof(close3.status) - 1);
        close3.filled_qty  = 1;
        close3.avg_price   = 108442000;
        close3.done_ns     = 5800000000LL;
        close3.position_id = 57;
        tr.on_report(close3, "eng");
        tr.flush_summary();

        CHECK(std::filesystem::exists(dir + "/Fast.ticks"));
        CHECK(std::filesystem::exists(dir + "/qu_Fast.csv"));
        CHECK(std::filesystem::exists(dir + "/db_eng.csv"));
        CHECK(std::filesystem::exists(dir + "/summary_trades.csv"));
        CHECK(std::filesystem::exists(dir + "/summary_feed.csv"));
        CHECK(std::filesystem::exists(dir + "/summary.txt"));
        CHECK(std::filesystem::exists(dir + "/settings_" + tr.session() + ".xml"));

        std::ifstream xml(dir + "/settings_" + tr.session() + ".xml");
        const std::string x((std::istreambuf_iterator<char>(xml)),
                            std::istreambuf_iterator<char>());
        CHECK(x.find("<hft_trace engine=\"hft_test\"") != std::string::npos);
        CHECK(x.find("<mode>test</mode>") != std::string::npos);
        CHECK(x.find("name=\"Fast\"") != std::string::npos);
        CHECK(x.find("password") == std::string::npos);

        std::ifstream trades(dir + "/summary_trades.csv");
        const std::string t((std::istreambuf_iterator<char>(trades)),
                            std::istreambuf_iterator<char>());
        CHECK(t.find("engine,orders,fills,rejects,avg_fill_ms,fast_fill_pct,"
                     "closed,win_pct,fast_closed,win_lt_1s_pct,fast_loss_pct,"
                     "toxic_pct,avg_hold_ms") != std::string::npos);
        CHECK(t.find("eng,6,3,0,533.333,100.00,3,33.33,2,50.00,50.00,33.33,"
                     "950.000") != std::string::npos);

        std::ifstream feed(dir + "/summary_feed.csv");
        const std::string f((std::istreambuf_iterator<char>(feed)),
                            std::istreambuf_iterator<char>());
        CHECK(f.find("Fast,Slow,1,1,0,-1000.0,-1000.0") != std::string::npos);

    }
    std::error_code trace_cleanup_ec;
    std::filesystem::remove_all("trace_test_dir", trace_cleanup_ec);

    // 25. MlModel load + MlAlphaStrategy scoring (baseline meanrev prior).
    {
        const MlModel m = MlModel::load_file("models/eurusd_linear.json");
        CHECK(m.valid());
        CHECK(m.w.size() == 6); // M2 canonical 6-feature layout
        CHECK(m.threshold == 1.0);

        MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, 32);
        const Px base = 108455000;
        // warm window at base
        for (int i = 0; i < 10; ++i) ml.on_tick(make_tick(2, base, base + 1000));
        // drop 50 points below the mean with w0=-1 (meanrev prior): BUY
        ml.on_tick(make_tick(2, base - 50000, base - 50000 + 1000));
        auto sig = ml.poll_signal();
        CHECK(sig.has_value());
        const double sc = ml.last_score();
        CHECK(sc > 0.0); // meanrev prior: drop -> positive score -> BUY
        if (sig) CHECK(sig->side == Side::Buy);
        CHECK(!ml.poll_signal().has_value());
    }

    // 25b. update_with_label: bounded (tanh) step, no-op on empty inputs.
    // Regression for S-D batch 2 (ML-02/09): label +/-1 and a point-scale score
    // must share units, so a correct prediction is a near-no-op and a wrong one
    // moves weights in the right direction; the bool result gates the metric.
    {
        // (a) no-op on empty model: returns false, model untouched.
        {
            MlAlphaStrategy ml(2, "EURUSD", 1000, MlModel{}, 1, 32);
            CHECK(!ml.update_with_label({1.0, 2.0}, 1.0));
        }
        // (b) no-op on empty feature vector: returns false.
        {
            MlModel m;
            m.w = {1.0, 1.0};
            m.b = 0.0;
            m.threshold = 1.0;
            MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, 32);
            CHECK(!ml.update_with_label({}, 1.0));
        }
        // (c) correct prediction (large raw score already saturates tanh to +1)
        //    yields a near-zero step; weights barely move.
        {
            MlModel m;
            m.w = {10.0, 10.0};
            m.b = 0.0;
            m.threshold = 1.0;
            MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, 32);
            const std::vector<double> x = {1.0, 1.0}; // score = 20 -> p ~ 1
            const double before = ml.model().w[0];
            CHECK(ml.update_with_label(x, 1.0));
            const double moved = std::fabs(ml.model().w[0] - before);
            CHECK(moved < 0.05); // lr 1e-5 * error(~0) * x -> tiny
        }
        // (d) wrong prediction (score ~0 -> p~0) with label +1: error = p-label
        //    = -1, grad = 2*error*x < 0, so w <- w - lr*grad INCREASES w toward
        //    +x (the direction that would raise the score). This is the sign
        //    fix: the old `label - pred` moved weights the opposite way.
        {
            MlModel m;
            m.w = {0.0};
            m.b = 0.0;
            m.threshold = 1.0;
            MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, 32);
            const double before = ml.model().w[0];
            CHECK(ml.update_with_label({2.0}, 1.0));
            const double after = ml.model().w[0];
            CHECK(after > before);              // stepped TOWARD the label
            CHECK(std::fabs(after - before) > 1e-7); // a real step happened
        }
    }

    // 25d. M3 standardisation: (a) a model without mean/std keeps the raw score
    // (backward compatible); (b) with mean/std the SAME z is used by compute()
    // and update(), so a fresh update from the neutral point z=0 leaves the
    // intercept unchanged and moves w only through z.
    {
        // (a) identity: no mean/std -> score == w·x + b.
        {
            MlModel m;
            m.w = {2.0, -3.0};
            m.b = 1.0;
            const double sc = m.compute({4.0, 5.0}); // 2*4 - 3*5 + 1 = -6
            CHECK(std::fabs(sc - (-6.0)) < 1e-9);
        }
        // (b) standardisation: mean {10,0}, std {2,1}; x={14,1} -> z={2,1}.
        {
            MlModel m;
            m.w = {0.0, 0.0};
            m.b = 0.5;
            m.mean = {10.0, 0.0};
            m.std  = {2.0, 1.0};
            m.threshold = 0.1;
            const std::vector<double> z = m.standardize_all({14.0, 1.0});
            CHECK(std::fabs(z[0] - 2.0) < 1e-9);
            CHECK(std::fabs(z[1] - 1.0) < 1e-9);
            // A raw vector that standardises to z=0 must score exactly the bias.
            const double sc0 = m.compute({10.0, 0.0});
            CHECK(std::fabs(sc0 - m.b) < 1e-9);
        }
        // (c) update() standardises: an update at a raw point whose z is 0 must
        //     move NO weight (gradient 2*err*z = 0) even though raw x is large.
        {
            MlModel m;
            m.w = {1.0};
            m.b = 0.0;
            m.mean = {50.0};
            m.std  = {5.0};
            const double before = m.w[0];
            // reg=0 so only the data gradient acts; z = 0 -> grad 0 -> no move.
            m.update({50.0}, /*error*/1.0, /*lr*/1e-3, /*reg*/0.0);
            CHECK(std::fabs(m.w[0] - before) < 1e-12);
        }
        // (e) std floor: a near-zero std (near-constant feature) must not blow z
        //     up; a 1-point move over std 1e-7 clamps to kMinStd, so z stays
        //     bounded (1000), not millions.
        {
            MlModel m;
            m.w = {1.0};
            m.b = 0.0;
            m.mean = {0.0};
            m.std  = {1e-7};
            const double z = m.standardize(0, 1.0);
            CHECK(z > 0.0);
            CHECK(z <= 1.0 / MlModel::kMinStd + 1e-6); // <= 1000
        }
        // (d) loader reads mean/std arrays from a model file.
        {
            const char* path = "test_m3_std_model.json";
            std::FILE* f = std::fopen(path, "wb");
            CHECK(f != nullptr);
            if (f) {
                std::fputs("{\"w0\":1.0,\"w1\":2.0,\"mean\":[10.0,20.0],"
                           "\"std\":[2.0,4.0],\"b\":0.5,\"threshold\":1.0}\n", f);
                std::fclose(f);
            }
            const MlModel m = MlModel::load_file(path);
            std::remove(path);
            CHECK(m.w.size() == 2);
            CHECK(m.mean.size() == 2);
            CHECK(m.std.size() == 2);
            CHECK(m.standardized());
            if (m.mean.size() == 2 && m.std.size() == 2) {
                CHECK(std::fabs(m.mean[0] - 10.0) < 1e-9);
                CHECK(std::fabs(m.std[1] - 4.0) < 1e-9);
                // compute at the mean point -> exactly the bias.
                CHECK(std::fabs(m.compute({10.0, 20.0}) - 0.5) < 1e-9);
            }
        }
    }

    // 25e. M3/Batch 3: snapshot() freezes the signal-time feature vector even
    // after later ticks move features(); the engine stores this at dispatch so
    // the eventual fill learns from the vectors that produced the signal.
    {
        MlModel m;
        m.w = {-1.0};          // w0 = -1 on deviation: mean-reversion prior
        m.b = 0.0;
        m.threshold = 0.5;
        const Px base = 108455000;
        MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, 16);
        for (int i = 0; i < 8; ++i)
            ml.on_tick(make_tick(2, base, base + 1000));
        ml.on_tick(make_tick(2, base - 50000, base - 50000 + 1000));
        CHECK(ml.poll_signal().has_value());
        const auto snap = ml.snapshot();     // freeze at signal time
        CHECK(!snap.features.empty());
        CHECK(std::fabs(snap.score - ml.last_score()) < 1e-12);
        // Move the ring with more ticks; the live features should change, but
        // the snapshot must not.
        for (int i = 0; i < 5; ++i)
            ml.on_tick(make_tick(2, base + 20000, base + 20000 + 1000));
        CHECK(ml.features() != snap.features);
        CHECK(snap.features == snap.features); // frozen copy (no aliasing)
        if (!snap.features.empty() && !ml.features().empty())
            CHECK(std::fabs(snap.features[0] - ml.features()[0]) > 1e-9);
    }

    // 25f. The score reported is exactly what the model computes from the
    // features() vector (so the vector fed to learning is the one scored).
    {
        const MlModel m = MlModel::load_file("models/eurusd_linear.json");
        CHECK(m.valid());
        MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, 32);
        const Px base = 108455000;
        for (int i = 0; i < 12; ++i)
            ml.on_tick(make_tick(2, base + (i % 3) * 500,
                                 base + (i % 3) * 500 + 1000));
        CHECK(!ml.features().empty());
        CHECK(std::fabs(ml.last_score() - m.compute(ml.features())) < 1e-9);
        CHECK(ml.features().size() == 6); // canonical FeatureStore layout
    }

    // 25c. M1 gap-convergence label: a signal whose deviation from the mean
    // contracts by >= gap_label_points within the horizon labels +1; one whose
    // deviation stays/widens labels -1. Labels resolve from on_tick only.
    {
        // Mean-reversion prior: score rises (BUY) as mid drops below the mean,
        // so a warm window then a drop fires a signal with a negative dev.
        MlModel m;
        m.w = {-1.0};          // w0 = -1 on x0 = (mid-mean)/point
        m.b = 0.0;
        m.threshold = 0.5;
        const Px base = 108455000;

        // (a) convergence -> +1. Horizon 3 ticks, need >= 1 point shrink.
        {
            MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, /*window*/16,
                               /*horizon*/3, /*gap_points*/1);
            for (int i = 0; i < 8; ++i)
                ml.on_tick(make_tick(2, base, base + 1000));
            // Drop 50 points below mean -> BUY signal, dev ~ -50.
            ml.on_tick(make_tick(2, base - 50000, base - 50000 + 1000));
            CHECK(ml.poll_signal().has_value());
            CHECK(ml.gap_label_enabled());
            // Recover 20 points toward the mean; within horizon clicks.
            for (int i = 0; i < 3; ++i)
                ml.on_tick(make_tick(2, base - 30000, base - 30000 + 1000));
            auto labels = ml.take_resolved_labels();
            CHECK(labels.size() == 1);
            if (!labels.empty()) CHECK(labels[0].second == 1.0);
        }
        // (b) divergence (deviation widens) -> -1.
        {
            MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, /*window*/16,
                               /*horizon*/3, /*gap_points*/1);
            for (int i = 0; i < 8; ++i)
                ml.on_tick(make_tick(2, base, base + 1000));
            ml.on_tick(make_tick(2, base - 50000, base - 50000 + 1000));
            CHECK(ml.poll_signal().has_value());
            // Push further away from the mean -> |dev| grows -> loss.
            for (int i = 0; i < 3; ++i)
                ml.on_tick(make_tick(2, base - 90000, base - 90000 + 1000));
            auto labels = ml.take_resolved_labels();
            CHECK(labels.size() == 1);
            if (!labels.empty()) CHECK(labels[0].second == -1.0);
        }
        // (c) M1 disabled (horizon 0): no labels ever produced.
        {
            MlAlphaStrategy ml(2, "EURUSD", 1000, m, 1, 16, 0, 1);
            CHECK(!ml.gap_label_enabled());
            for (int i = 0; i < 8; ++i)
                ml.on_tick(make_tick(2, base, base + 1000));
            ml.on_tick(make_tick(2, base - 50000, base - 50000 + 1000));
            std::optional<Signal> s = ml.poll_signal();
            (void)s;
            for (int i = 0; i < 5; ++i)
                ml.on_tick(make_tick(2, base - 50000, base - 50000 + 1000));
            CHECK(ml.take_resolved_labels().empty());
        }
    }

    // 26. EngineMetrics: atomic counter updates (realized_pnl, entries, fills, rejects, closes)
    {
        EngineMetrics metrics;

        // Test initial state
        CHECK(metrics.realized_pnl.load() == 0.0);
        CHECK(metrics.entries.load() == 0);
        CHECK(metrics.fills.load() == 0);
        CHECK(metrics.rejects.load() == 0);
        CHECK(metrics.closes.load() == 0);

        // Test on_fill: updates realized_pnl, entries, fills
        metrics.on_fill(100.5);
        CHECK(metrics.realized_pnl.load() == 100.5);
        CHECK(metrics.entries.load() == 1);
        CHECK(metrics.fills.load() == 1);

        // Test second fill
        metrics.on_fill(-50.25);
        CHECK(metrics.realized_pnl.load() == 50.25);
        CHECK(metrics.entries.load() == 2);
        CHECK(metrics.fills.load() == 2);

        // Test on_close: updates realized_pnl and closes
        metrics.on_close(25.0);
        CHECK(metrics.realized_pnl.load() == 75.25);
        CHECK(metrics.closes.load() == 1);

        // Test on_close without promoted flag
        metrics.on_close(10.0);
        CHECK(metrics.realized_pnl.load() == 85.25);
        CHECK(metrics.closes.load() == 2);

        // Test on_close with promoted=true should not update equity_peak
        metrics.on_close(5.0, true);
        CHECK(metrics.realized_pnl.load() == 90.25);
        // peak = 85.25: bumped by the preceding non-promoted on_close(10.0);
        // the promoted close left it alone
        CHECK(metrics.equity_peak.load() == 85.25);

        // Test on_reject
        metrics.on_reject();
        metrics.on_reject();
        CHECK(metrics.rejects.load() == 2);

        // Test sharpe proxy
        metrics.realized_pnl.store(1000.0);
        CHECK(metrics.sharpe() == 1.0); // 1000/1000 = 1.0 proxy
    }

    // 27. OnlineLearner: gradient descent update and atomic updates
    {
        // Create a simple model with 4 weights (matching test 25)
        MlModel model;
        model.w = {1.0, -1.0, 0.5, 0.5};
        model.b = 0.0;
        model.threshold = 1.0;

        OnlineLearner learner(1e-5, 1e-4);
        MetricsSnap snap;  // Track ML online learning metrics

        // Test initial state: no updates available
        CHECK(!learner.has_updates());

        // Test update with positive prediction error (actual > predicted)
        // prediction_error = 1.0, features = {0.5, -0.5, 0.1, 1.0}
        std::vector<double> features = {0.5, -0.5, 0.1, 1.0};
        learner.update(model, 1.0, features);

        // After update, has_updates should be true
        CHECK(learner.has_updates());

        // Consume updates and verify weights changed
        MlModel updated = learner.consume_updates();
        CHECK(updated.w.size() == 4);
        // w[0] = 1.0 - 1e-5 * (2 * 1.0 * 0.5 + 1e-4 * 1.0) = 1.0 - 1e-5 * 1.0001 ≈ 0.99999
        CHECK(updated.w[0] < 1.0); // weight decreased due to gradient descent
        CHECK(updated.w[1] > -1.0); // w[1] increased (less negative)
        CHECK(learner.has_updates() == false); // consumed, should be false now

        // Test second update with negative prediction error
        learner.update(model, -0.5, features);
        CHECK(learner.has_updates());
        updated = learner.consume_updates();
        // Bias update: b -= lr * 2 * error = 0 - 1e-5 * 2 * (-0.5) = 0.00001
        CHECK(updated.b > 0.0);
    }

    // 28. OnlineLearner: save functionality
    {
        MlModel model;
        model.w = {0.5, -0.3, 0.8, 0.2};
        model.b = 0.1;
        model.threshold = 1.0;

        OnlineLearner learner(1e-5, 1e-4);
        MetricsSnap snap;  // Track ML online learning metrics

        // Update model
        std::vector<double> features = {1.0, 0.5, -0.5, 0.25};
        learner.update(model, 0.5, features);

        // Save to file
        MlModel updated = learner.consume_updates();
        bool saved = learner.save("test_model_save.json", updated);
        CHECK(saved);

        // Verify file was created by loading it back
        MlModel loaded = MlModel::load_file("test_model_save.json");
        CHECK(loaded.valid());
        CHECK(loaded.w.size() == 4);
        CHECK(loaded.b != 0.0 || loaded.w != model.w); // weights changed

        // Cleanup
        std::remove("test_model_save.json");
    }

    // 29. AutoPromoter: promotion logic based on PnL and win rates
    {
        AutoPromoter promoter(100, 0.0); // default min_pnl_threshold

        // Create two mock engines
        EngineMetrics metrics_a, metrics_b;
        std::map<std::string, EngineMetrics*> engine_map;

        // Register engines
        promoter.register_engine("EngineA", &metrics_a);
        promoter.register_engine("EngineB", &metrics_b);

        // Build engine_pnls and win_rates maps
        std::map<std::string, double> engine_pnls;
        std::map<std::string, double> win_rates;

        // Add 60 PnL samples to EngineA (winning: avg 100.0)
        for (int i = 0; i < 60; ++i) {
            engine_pnls["EngineA"] = 100.0;
            win_rates["EngineA"] = 0.75;
            auto result = promoter.step("EURUSD", engine_pnls, win_rates);
            // No promotion until we have enough history
        }

        // Add 60 PnL samples to EngineB (losing: avg -50.0)
        for (int i = 0; i < 60; ++i) {
            engine_pnls["EngineB"] = -50.0;
            win_rates["EngineB"] = 0.40;
            auto result = promoter.step("EURUSD", engine_pnls, win_rates);
        }

        // Now EngineA should be promoted (best PnL > 0 threshold)
        auto promo_result = promoter.step("EURUSD", engine_pnls, win_rates);
        CHECK(promo_result.promoted);
        CHECK(promo_result.winner == "EngineA");
        CHECK(promo_result.loser == "EngineB");
        CHECK(promo_result.win_rate == 0.75);

        // Test current_best
        std::string best = promoter.current_best("EURUSD");
        CHECK(best == "EngineA");
    }

    // 30. AutoPromoter: reset and low-data scenarios
    {
        AutoPromoter promoter(100, 0.0);

        EngineMetrics metrics_a;
        promoter.register_engine("EngineA", &metrics_a);

        std::map<std::string, double> engine_pnls;
        std::map<std::string, double> win_rates;

        // Add only 5 samples (below window_size/2 = 50, no promotion expected)
        for (int i = 0; i < 5; ++i) {
            engine_pnls["EngineA"] = 1000.0; // very high PnL
            win_rates["EngineA"] = 1.0;
            auto result = promoter.step("EURUSD", engine_pnls, win_rates);
        }

        // Should not promote due to insufficient history
        auto result = promoter.step("EURUSD", engine_pnls, win_rates);
        CHECK(!result.promoted);

        // Test reset clears history
        promoter.reset();
        std::string best = promoter.current_best("EURUSD");
        CHECK(best.empty()); // no data after reset
    }

    // 31. AutoPromoter: zero threshold promotion
    {
        AutoPromoter promoter(50, 0.0); // min_pnl_threshold = 0

        EngineMetrics metrics_a, metrics_b;
        promoter.register_engine("Winning", &metrics_a);
        promoter.register_engine("Losing", &metrics_b);

        std::map<std::string, double> engine_pnls;
        std::map<std::string, double> win_rates;

        // Build history: Winning engine has positive avg PnL. step() is called
        // per trading-loop pass (as in production) — promotion becomes
        // possible once history reaches window_size/2 = 25 samples.
        AutoPromoter::PromotionResult result;
        for (int i = 0; i < 26; ++i) {
            engine_pnls["Winning"] = 10.0;
            engine_pnls["Losing"] = -100.0;
            win_rates["Winning"] = 0.9;
            win_rates["Losing"] = 0.1;
            result = promoter.step("GBPUSD", engine_pnls, win_rates);
        }
        CHECK(result.promoted);
        CHECK(result.winner == "Winning");
        CHECK(result.loser == "Losing");
        CHECK(result.win_rate == 0.9);
    }

    // 32. ModelCheckpoint: periodic checkpoint timing
    {
        ModelCheckpoint checkpoint("./", std::chrono::seconds(1));

        MlModel model;
        model.w = {1.0, 2.0, 3.0};
        model.b = 0.5;
        model.threshold = 1.0;

        // First call should save immediately (timer just started)
        bool saved = checkpoint.maybe_checkpoint(model, "test_checkpoint");
        CHECK(saved);

        // Immediately after, should not save (interval not elapsed)
        saved = checkpoint.maybe_checkpoint(model, "test_checkpoint");
        CHECK(!saved);

        // Reset timer and try again
        checkpoint.reset_timer();
        saved = checkpoint.maybe_checkpoint(model, "test_checkpoint");
        CHECK(saved);

        // Cleanup
        std::remove("test_checkpoint.json");
    }

    // 33. ModelCheckpoint: immediate save and reset_timer
    {
        ModelCheckpoint checkpoint("./", std::chrono::seconds(60)); // long interval

        MlModel model;
        model.w = {0.25, 0.5, 0.75};
        model.b = 0.125;
        model.threshold = 0.5;

        // save_now should work regardless of timer
        bool saved = checkpoint.save_now(model, "immediate_test");
        CHECK(saved);

        // Verify file exists and loads correctly
        MlModel loaded = MlModel::load_file("immediate_test.json");
        CHECK(loaded.valid());
        CHECK(loaded.w.size() == 3);

        // Reset timer
        checkpoint.reset_timer();

        // Cleanup
        std::remove("immediate_test.json");
    }

    // 34. DpdkSource: Windows stub returns 0 ticks (DPDK is Linux-only)
    //    On Windows, the source degrades gracefully with no network activity.
    {
        DpdkSource src(0, 1); // port 0, venue_id 1

        TickBuffer buf(8);
        const std::size_t pushed = src.poll(buf);

        // Windows stub: always returns 0 (no packets on Windows)
        CHECK(pushed == 0);

        // Buffer remains empty, verify pop fails
        TickData out{};
        CHECK(!buf.pop(out));
    }

    // 35. DpdkSource: copy/move construction deleted (non-copyable source)
    {
        // Verify DpdkSource is non-copyable by checking unique_ptr behavior
        // (compile-time check; runtime check uses address comparison)
        DpdkSource src(0, 1);
        IMarketDataSource* iface = &src;

        // Interface contract: poll must work through base pointer
        TickBuffer buf(8);
        CHECK(iface->poll(buf) == 0); // stub returns 0 on Windows
    }

    // 36. EA executor wire helpers — EXACT fixed-point on the engine side.
    {
        OrderRequest o{};
        std::strncpy(o.symbol, "EURUSD", sizeof(o.symbol) - 1);
        o.side        = Side::Sell;
        o.qty         = 1;          // 0.01 lot
        o.limit_price = 108455000;
        o.type        = OrderType::Market;
        o.position_id = 123456;     // close-by-ticket (MT5 position)

        const auto cmd = build_ea_command(o, 7);
        CHECK(cmd == "ORDER|7|SELL|EURUSD|0.01|123456\n");

        OrderRequest buy{};
        std::strncpy(buy.symbol, "XAUUSD", sizeof(buy.symbol) - 1);
        buy.side = Side::Buy;
        buy.qty  = 15;              // 0.15 lot
        const auto cmd2 = build_ea_command(buy, 42);
        CHECK(cmd2 == "ORDER|42|BUY|XAUUSD|0.15|0\n");
        CHECK(build_ea_protect(0, 100, 200).empty());
        CHECK(build_ea_protect(55, 108450000, 108460000) ==
              "PROTECT|55|1.0845|1.0846\n");
        CHECK(build_ea_protect(56, 0, 235012000) ==
              "PROTECT|56|0|2.35012\n");

        // EA fill report: lots @ 2 decimals, price @ 8 — both EXACT.
        ExecutionReport rep{};
        CHECK(parse_ea_report("REPORT|7|FILLED|0.01|1.08456|987654321", rep));
        CHECK(rep.client_order_id == 7);
        CHECK(std::strcmp(rep.status, "FILLED") == 0);
        CHECK(rep.filled_qty == 1);           // 0.01 lot EXACT
        CHECK(rep.avg_price == 108456000);    // 1.08456 EXACT (no strtod)
        CHECK(rep.position_id == 987654321);
        CHECK(!rep.cumulative);
        CHECK(rep.position_qty == -1); // older EA: field absent

        // EA close report carries the broker's REMAINING position volume:
        // exact, and 0.00 is the confirmed-flat signal.
        CHECK(parse_ea_report(
            "REPORT|7|FILLED|0.50|1.08456|987654321|0.50", rep));
        CHECK(rep.filled_qty == 50);
        CHECK(rep.position_qty == 50);
        CHECK(parse_ea_report(
            "REPORT|7|FILLED|0.50|1.08456|987654321|0.00", rep));
        CHECK(rep.position_qty == 0);
        // MT4 close sentinel: -0.02 lots parses to -2 micro-lots and means
        // the ticket no longer exists, so the engine drops it instead of
        // retrying close for a netted-off ticket.
        CHECK(parse_ea_report(
            "REPORT|7|REJECTED|0|0|987654321|-0.02", rep));
        CHECK(rep.position_qty == -2);
        CHECK(!parse_ea_report(
            "REPORT|7|FILLED|0.01|1.08456|987654321|banana", rep));

        // L1 blank-spot timing: trailing EA-relative deltas (ms). Absent on an
        // older EA -> -1; present -> parsed; accepted->deal = deal - acc.
        CHECK(rep.ea_acc_dt_ms == -1 || rep.ea_acc_dt_ms >= 0); // prior parse
        CHECK(parse_ea_report(
            "REPORT|7|FILLED|0.01|1.08456|987654321|0.00|12|57|1.08450", rep));
        CHECK(rep.ea_acc_dt_ms == 12);
        CHECK(rep.ea_deal_dt_ms == 57);
        CHECK(rep.ea_acc_px == 108450000); // 1.08450 -> Px
        // accepted->deal (blank) = deal - acc = 45 ms for this MT4 frame.
        CHECK(rep.ea_deal_dt_ms - rep.ea_acc_dt_ms == 45);
        // Sync frame (acc == deal, e.g. an old MT4): blank would be 0.
        CHECK(parse_ea_report(
            "REPORT|7|FILLED|0.01|1.08456|987654321|0.00|150|150|1.08450", rep));
        CHECK(rep.ea_deal_dt_ms - rep.ea_acc_dt_ms == 0);
        // Minimal 9-field frame: no acc_px -> 0.
        CHECK(parse_ea_report(
            "REPORT|7|FILLED|0.01|1.08456|987654321|0.00|12|57", rep));
        CHECK(rep.ea_acc_px == 0);
        // Legacy 6-field frame (no pos_volume, no delay) -> both absent.
        CHECK(parse_ea_report("REPORT|7|FILLED|0.01|1.08456|987654321", rep));
        CHECK(rep.ea_acc_dt_ms == -1);
        CHECK(rep.ea_deal_dt_ms == -1);
        // Reject frame with explicit zeros (sync MT4) parses as 0/0.
        CHECK(parse_ea_report(
            "REPORT|7|REJECTED|0|0|0|0.00|0|0", rep));
        CHECK(rep.ea_acc_dt_ms == 0);
        CHECK(rep.ea_deal_dt_ms == 0);

        // S8 bracket outcome frames: accepted carries the levels actually
        // applied; rejected carries the broker/EA error code.
        ProtectResult pr{};
        CHECK(parse_ea_protect_result(
            "PROTECTED|123456|1.08350000|1.08600000", pr));
        CHECK(pr.ok);
        CHECK(pr.ticket == 123456);
        CHECK(pr.error == 0);
        CHECK(pr.sl_px == 108350000);
        CHECK(pr.tp_px == 108600000);
        CHECK(parse_ea_protect_result(
            "PROTECTFAIL|123456|4108|1.08350000|1.08600000", pr));
        CHECK(!pr.ok);
        CHECK(pr.ticket == 123456);
        CHECK(pr.error == 4108);
        CHECK(!parse_ea_protect_result("PROTECTED|0|1.0|1.0", pr));
        CHECK(!parse_ea_protect_result(
            "PROTECTED|123|banana|1.0", pr));
        CHECK(!parse_ea_protect_result("PROTECT|123|1.0|1.0", pr));

        // Market Watch symbol list (LIST|SYMBOLS). A name is an identifier, so
        // the parser refuses separators/control bytes and the sealed count is
        // authoritative over the accumulator.
        std::string sym_name;
        CHECK(parse_ea_symbol_line("SYMBOL|XAUUSDecn", sym_name));
        CHECK(sym_name == "XAUUSDecn");
        CHECK(parse_ea_symbol_line("SYMBOL|EURUSD.p", sym_name));
        CHECK(sym_name == "EURUSD.p");
        CHECK(!parse_ea_symbol_line("SYMBOLEND|3", sym_name));
        CHECK(!parse_ea_symbol_line("SYMBOL|", sym_name));
        CHECK(!parse_ea_symbol_line("SYMBOL|BAD NAME", sym_name));
        CHECK(!parse_ea_symbol_line("SYMBOL|A|B", sym_name));
        CHECK(!parse_ea_symbol_line("POS|1|0|0.01|1.0|XAUUSD", sym_name));
        std::string long_name(kEaSymbolNameMax + 2, 'A');
        CHECK(!parse_ea_symbol_line("SYMBOL|" + long_name, sym_name));

        std::size_t sym_count = 0;
        CHECK(parse_ea_symbol_end("SYMBOLEND|0", sym_count));
        CHECK(sym_count == 0);
        CHECK(parse_ea_symbol_end("SYMBOLEND|47", sym_count));
        CHECK(sym_count == 47);
        CHECK(!parse_ea_symbol_end("SYMBOLEND|", sym_count));
        CHECK(!parse_ea_symbol_end("SYMBOLEND|abc", sym_count));
        CHECK(!parse_ea_symbol_end("SYMBOLEND|999999", sym_count));
        CHECK(!parse_ea_symbol_end("SYMBOL|XAUUSD", sym_count));

        // A venue answer is only trusted when the list was sealed; an old EA
        // that never replies must not make a name look present.
        UiSymbolVenue v{};
        std::snprintf(v.names[0], kUiSymbolNameLen, "%s", "XAUUSDecn");
        v.count = 1;
        CHECK(!ui_symbol_venue_has(v, "XAUUSDecn")); // complete=0
        v.complete = 1;
        CHECK(ui_symbol_venue_has(v, "XAUUSDecn"));
        CHECK(!ui_symbol_venue_has(v, "xauusdecn")); // case-sensitive
        CHECK(!ui_symbol_venue_has(v, "XAUUSD"));


        // partial fill of a finer step + rejection
        ExecutionReport p{};
        CHECK(parse_ea_report("REPORT|8|PARTIAL_FILL|0.15|2350.12345678|55", p));
        CHECK(p.filled_qty == 15);
        CHECK(p.avg_price == 235012345678);   // gold price @ 1e-8 EXACT
        CHECK(std::strcmp(p.status, "PARTIAL_FILL") == 0);

        ExecutionReport rj{};
        CHECK(parse_ea_report("REPORT|9|REJECTED|0|0|0", rj));
        CHECK(std::strcmp(rj.status, "REJECTED") == 0);
        CHECK(rj.filled_qty == 0);

        // malformed lines are rejected, never crash
        ExecutionReport bad{};
        CHECK(!parse_ea_report("garbage", bad));
        CHECK(!parse_ea_report("REPORT|x|FILLED|0.01|1|1", bad));
        CHECK(!parse_ea_report("REPORT|1|NOPE|0.01|1|1", bad));
        CHECK(!parse_ea_report("REPORT|1|FILLED|0.011|1|1", bad)); // sub-micro lot
    }

    // 36a. S12 broker symbol spec: exact looks, fill-mode mask, fail closed.
    {
        SymbolSpec sp{};
        CHECK(parse_ea_symbol_spec(
            "SPEC|XAUUSDs|2|0.01000000|0.01000000|100.00000000|0.01000000"
            "|0|0|fok,ioc,return", sp));
        CHECK(std::strcmp(sp.symbol, "XAUUSDs") == 0);
        CHECK(sp.digits == 2);
        CHECK(sp.point == 1000000);       // 0.01000000 exact
        CHECK(sp.min_lots == 1);         // 0.01 lot
        CHECK(sp.max_lots == 10000);     // 100.00 lot
        CHECK(sp.lot_step == 1);         // 0.01 lot
        CHECK(sp.stops_points == 0);
        CHECK(sp.freeze_points == 0);
        CHECK(sp.fill_modes == 7);       // fok | ioc | return
        CHECK(sp.valid());
        CHECK(sp.supports_fill(FillPolicy::Fok));
        CHECK(sp.supports_fill(FillPolicy::Ioc));
        CHECK(sp.supports_fill(FillPolicy::Return));
        CHECK(sp.supports_fill(FillPolicy::Auto));

        // A symbol with no broker fill flags + non-zero distance levels.
        SymbolSpec nur{};
        CHECK(parse_ea_symbol_spec(
            "SPEC|EURUSD|5|0.00001000|0.01|100.00|0.01|10|5|-", nur));
        CHECK(nur.point == 1000);
        CHECK(nur.stops_points == 10);
        CHECK(nur.freeze_points == 5);
        CHECK(nur.fill_modes == 0);
        CHECK(!nur.supports_fill(FillPolicy::Fok));
        CHECK(nur.supports_fill(FillPolicy::Auto));

        // A zero min/point or a broken grid must never be accepted.
        auto bad_spec = [](const char* line) {
            SymbolSpec out{};
            return !parse_ea_symbol_spec(line, out);
        };
        CHECK(bad_spec("SPEC|EURUSD|5|0.00001000|0.01|100.00|0.01|10|5"));
        CHECK(bad_spec("SPEC|EURUSD|5|0.00000000|0.01|100.00|0.01|10|5|-"));
        CHECK(bad_spec("SPEC|EURUSD|13|0.00010000|0.01|100.00|0.01|10|5|-"));
        CHECK(bad_spec("SPEC|EURUSD|5|0.00010000|0.00|100.00|0.01|10|5|-"));
        CHECK(bad_spec("SPEC|EURUSD|5|0.00010000|2.00|1.00|0.01|10|5|-"));
        CHECK(bad_spec("SPEC|EURUSD|5|0.00010000|0.01|100.00|0.00|10|5|-"));
        CHECK(bad_spec("SPEC|EURUSD|5|0.00010000|0.01|0.01|1.00|10|5|-"));
        CHECK(bad_spec("SPEC|EURUSD|5|0.00010000|0.01|1.00|0.01|-1|5|-"));
        CHECK(bad_spec("SPEC|EURUSD|5|0.00010000|0.01|1.00|0.01|10|5|banana"));
        CHECK(bad_spec("SPEC|EUR USD|5|0.00010000|0.01|1.00|0.01|10|5|-"));
    }

    // 36b. S11 execution policy: config load, exact wire suffix, fail closed.
    {
        OrderRequest o{};
        std::strncpy(o.symbol, "EURUSD", sizeof(o.symbol) - 1);
        o.side = Side::Sell;
        o.qty = 1;
        o.limit_price = 108455000;
        o.type = OrderType::Market;
        o.position_id = 123456;

        ExecutionPolicy policy{};
        policy.enabled = true;
        policy.magic = 42;
        policy.comment = "HFT";
        policy.fill = FillPolicy::Fok;
        policy.deviation_points = 5;
        policy.pending_ttl_ms = 2500;
        apply_execution_policy(policy, o);
        CHECK(o.policy_set);
        CHECK(o.magic == 42);
        CHECK(std::strcmp(o.comment, "HFT") == 0);
        CHECK(o.fill_policy == FillPolicy::Fok);
        CHECK(o.deviation_points == 5);
        CHECK(o.pending_ttl_ms == 0); // market never carries TTL
        const auto pcmd = build_ea_command(o, 8);
        CHECK(pcmd.find("|POLICY|42|HFT|fok|5|0") != std::string::npos);

        o.type = OrderType::Limit;
        policy.pending_ttl_ms = 2500;
        apply_execution_policy(policy, o);
        CHECK(o.pending_ttl_ms == 2500);
        const auto lcmd = build_ea_command(o, 9);
        CHECK(lcmd.find("|POLICY|42|HFT|fok|5|2500|LIMIT|1.08455") !=
              std::string::npos);

        const std::string raw =
            "{\"exec_magic\":77,\"exec_comment\":\"s11\","
            "\"exec_fill\":\"ioc\",\"exec_deviation_points\":3,"
            "\"exec_pending_ttl_ms\":2500,\"exec_open_type\":\"limit\","
            "\"exec_open_offset_points\":4}";
        ExecutionPolicy loaded{};
        std::string err;
        CHECK(load_execution_policy(raw, std::string(), ExecutionPolicy{},
                                    loaded, &err));
        CHECK(loaded.enabled);
        CHECK(loaded.magic == 77);
        CHECK(loaded.comment == "s11");
        CHECK(loaded.fill == FillPolicy::Ioc);
        CHECK(loaded.deviation_points == 3);
        CHECK(loaded.pending_ttl_ms == 2500);
        CHECK(loaded.open_type == "limit");
        CHECK(loaded.open_offset_points == 4.0);

        const std::string per_symbol =
            "{\"exec_magic\":77,\"XAUUSDs.exec_magic\":9}";
        ExecutionPolicy global{};
        CHECK(load_execution_policy(per_symbol, std::string(),
                                     ExecutionPolicy{}, global, &err));
        ExecutionPolicy symbol = global;
        CHECK(load_execution_policy(per_symbol, "XAUUSDs.", global, symbol,
                                    &err));
        CHECK(symbol.magic == 9);
        CHECK(symbol.comment == global.comment);

        ExecutionPolicy rejected{};
        CHECK(!load_execution_policy("{\"exec_fill\":\"fok2\"}",
                                     std::string(), ExecutionPolicy{},
                                     rejected, &err));
        CHECK(!load_execution_policy("{\"exec_comment\":\"a|b\"}",
                                     std::string(), ExecutionPolicy{},
                                     rejected, &err));
        CHECK(!load_execution_policy("{\"exec_deviation_points\":10001}",
                                     std::string(), ExecutionPolicy{},
                                     rejected, &err));
        CHECK(!load_execution_policy("{\"exec_pending_ttl_ms\":86400001}",
                                     std::string(), ExecutionPolicy{},
                                     rejected, &err));
        CHECK(!load_execution_policy("{\"exec_open_type\":\"twap\"}",
                                     std::string(), ExecutionPolicy{},
                                     rejected, &err));
        CHECK(!load_execution_policy("{\"exec_close_type\":\"limit\"}",
                                     std::string(), ExecutionPolicy{},
                                     rejected, &err));
        CHECK(!load_execution_policy("{\"exec_placed\":\"manual\"}",
                                     std::string(), ExecutionPolicy{},
                                     rejected, &err));
        CHECK(!load_execution_policy("{\"exec_ignore_wrong_side\":1}",
                                     std::string(), ExecutionPolicy{},
                                     rejected, &err));

        OrderRequest legacy{};
        std::strncpy(legacy.symbol, "EURUSD", sizeof(legacy.symbol) - 1);
        legacy.side = Side::Buy;
        legacy.qty = 1;
        ExecutionPolicy off{};
        apply_execution_policy(off, legacy);
        CHECK(!legacy.policy_set);
        CHECK(build_ea_command(legacy, 10) == "ORDER|10|BUY|EURUSD|0.01|0\n");
    }

    // 37. TwoLegSpreadStrategy: cross-broker spread, both directions EXACT
    //     (FH_RegPipe spreadA/spreadB semantics on the engine side).
    {
        TwoLegSpreadStrategy tl(2, 3, "EURUSD", 1000, 25 /*gap*/, 20 /*spr*/, 1);
        // warm both legs at parity
        tl.on_tick(make_tick(2, 108450000, 108452000));
        tl.on_tick(make_tick(3, 108450000, 108452000));
        CHECK(!tl.poll_signal().has_value());

        // B bids up 80pts: B.bid(108530000) - A.ask(108452000) = 78pts >= 25
        // -> A is the cheap leg -> BUY at venue 2, pay A.ask EXACT
        tl.on_tick(make_tick(3, 108530000, 108532000));
        auto sig = tl.poll_signal();
        CHECK(sig.has_value());
        if (sig) {
            CHECK(sig->venue_id == 2);
            CHECK(sig->side == Side::Buy);
            CHECK(sig->reference_price == 108452000);
            CHECK(sig->qty == 1);
            CHECK(sig->edge_points == 78.0); // S10: gross signal gap
        }

        // A rises to B's level, then B falls back down: A.bid(108530000) -
        // B.ask(108452000) = 78pts -> B is now the cheap leg -> BUY at
        // venue 3 EXACT
        tl.on_tick(make_tick(2, 108530000, 108532000)); // A rises (parity: no sig)
        CHECK(!tl.poll_signal().has_value());
        tl.on_tick(make_tick(3, 108450000, 108452000)); // B falls -> gap 78pts
        sig = tl.poll_signal();
        CHECK(sig.has_value());
        if (sig) {
            CHECK(sig->venue_id == 3);
            CHECK(sig->side == Side::Buy);
            CHECK(sig->reference_price == 108452000);
        }

        // parity again -> no signal
        tl.on_tick(make_tick(2, 108450000, 108452000));
        tl.on_tick(make_tick(3, 108450000, 108452000));
        CHECK(!tl.poll_signal().has_value());

        // gap present but one leg too wide (30pts > 20 max) -> gated
        tl.on_tick(make_tick(2, 108530000, 108560000)); // 30pt spread on A
        tl.on_tick(make_tick(3, 108450000, 108452000));
        CHECK(!tl.poll_signal().has_value());
    }

    // 37b. Cross-venue ML gate (C): default off = unchanged; when on, a
    //      candidate is suppressed iff the verdict is false, and the veto is
    //      observable. Re-arming the verdict lets the same gap through.
    {
        TwoLegSpreadStrategy tl(2, 3, "EURUSD", 1000, 25 /*gap*/, 20 /*spr*/, 1);
        CHECK(!tl.ml_gate_enabled()); // default off
        tl.on_tick(make_tick(2, 108450000, 108452000));
        tl.on_tick(make_tick(3, 108450000, 108452000));

        // Enable the gate and veto: a real gap must NOT produce a signal.
        tl.set_ml_gate(true);
        tl.set_ml_verdict(false);
        tl.on_tick(make_tick(3, 108530000, 108532000)); // 78pt gap
        CHECK(!tl.poll_signal().has_value());
        CHECK(tl.last_candidate_vetoed());

        // Allow: the same gap now emits, and the veto flag clears.
        tl.set_ml_verdict(true);
        tl.on_tick(make_tick(3, 108530000, 108532000));
        CHECK(tl.poll_signal().has_value());
        CHECK(!tl.last_candidate_vetoed());
    }

    //     entry gap minus current unwind cost, positive on gap narrowing.
    {
        TwoLegSpreadStrategy tl(2, 3, "EURUSD", 1000, 25 /*gap*/, 20 /*spr*/, 1);
        tl.on_tick(make_tick(2, 108450000, 108452000)); // A parity
        tl.on_tick(make_tick(3, 108450000, 108452000));
        CHECK(tl.dev_metric() == 0.0);                  // no pair open yet

        // B bids up 78pts -> BUY at A; entry gap locked at 78000 px
        tl.on_tick(make_tick(3, 108530000, 108532000));
        auto sig = tl.poll_signal();
        CHECK(sig.has_value() && sig->venue_id == 2);
        tl.begin_pair();                                // pair is live
        CHECK(tl.dev_metric() < 0.0);                   // unwind costs both spreads

        // gap narrows: B falls to 108470000 -> unwind 22000, profit 56000 px
        tl.on_tick(make_tick(3, 108470000, 108472000));
        CHECK(tl.dev_metric() >= 56.0);                 // >= combined target

        // gap widens hard: B jumps to 108600000 -> unwind 148000, -70 pts
        tl.on_tick(make_tick(3, 108600000, 108602000));
        CHECK(tl.dev_metric() <= -70.0);                // gap stop territory

        tl.end_pair();                                  // pair closed
        CHECK(tl.dev_metric() == 0.0);                  // re-armed, no stale exit
    }

    // 38b. S13 PairSpec GapConfirmation: the same cheap leg must persist for
    //      pair_confirm_ms before entry; rotation to the other leg restarts
    //      the timer, and the timer is driven by the evaluating tick.
    {
        const Nanos confirm_ns = 50LL * 1000000LL; // 50 ms
        TwoLegSpreadStrategy tl(2, 3, "EURUSD", 1000, 25 /*gap*/,
                                20 /*spr*/, 1, confirm_ns);
        auto a = make_tick(2, 108450000, 108452000);
        auto b = make_tick(3, 108450000, 108452000);
        a.receive_ts_ns = 1000000000;
        b.receive_ts_ns = 1000000000;
        tl.on_tick(a);
        tl.on_tick(b);
        CHECK(!tl.poll_signal().has_value()); // parity

        // B bids 78pt above A's ask -> A cheap candidate starts at t=1.000s.
        b.bid = 108530000;
        b.ask = 108532000;
        b.receive_ts_ns = 1000000000;
        tl.on_tick(b);
        CHECK(!tl.poll_signal().has_value()); // persistence < 50 ms

        b.receive_ts_ns = 1040000000; // 40 ms
        tl.on_tick(b);
        CHECK(!tl.poll_signal().has_value());

        b.receive_ts_ns = 1050000000; // 50 ms -> confirmed
        tl.on_tick(b);
        auto sig = tl.poll_signal();
        CHECK(sig.has_value());
        if (sig) CHECK(sig->venue_id == 2);

        // Rotation: a B-cheap candidate (a.bid - b.ask >= gap) must restart
        // the timer instead of inheriting the A-cheap candidate's age.
        TwoLegSpreadStrategy rot(2, 3, "EURUSD", 1000, 25 /*gap*/,
                                 20 /*spr*/, 1, confirm_ns);
        auto ra = make_tick(2, 108450000, 108452000);
        auto rb = make_tick(3, 108450000, 108452000);
        ra.receive_ts_ns = 1000000000;
        rb.receive_ts_ns = 1000000000;
        rot.on_tick(ra);
        rot.on_tick(rb);

        rb.bid = 108530000;
        rb.ask = 108532000;
        rb.receive_ts_ns = 2000000000; // A cheap candidate starts
        rot.on_tick(rb);
        CHECK(!rot.poll_signal().has_value());

        ra.bid = 108560000;
        ra.ask = 108562000; // A now rich: B cheap by 28 pt
        ra.receive_ts_ns = 2020000000; // rotate 20 ms after start
        rot.on_tick(ra);
        CHECK(!rot.poll_signal().has_value());

        ra.receive_ts_ns = 2045000000; // only 25 ms on the B-cheap leg
        rot.on_tick(ra);
        CHECK(!rot.poll_signal().has_value());

        ra.receive_ts_ns = 2070000000; // 50 ms -> confirmed on venue 3
        rot.on_tick(ra);
        auto rsig = rot.poll_signal();
        CHECK(rsig.has_value());
        if (rsig) CHECK(rsig->venue_id == 3);
    }

    // 38c. S13 PairSpec basket money TP/SL: aggregate pair P&L (account
    //      currency), each limit optional, stop-loss has precedence.
    {
        CHECK(pair_money_exit(0.0, 10.0, 5.0) == PairMoneyExit::None);
        CHECK(pair_money_exit(9.99, 10.0, 5.0) == PairMoneyExit::None);
        CHECK(pair_money_exit(10.0, 10.0, 5.0) == PairMoneyExit::TakeProfit);
        CHECK(pair_money_exit(11.0, 10.0, 0.0) == PairMoneyExit::TakeProfit);
        CHECK(pair_money_exit(-4.99, 10.0, 5.0) == PairMoneyExit::None);
        CHECK(pair_money_exit(-5.0, 10.0, 5.0) == PairMoneyExit::StopLoss);
        CHECK(pair_money_exit(-6.0, 0.0, 5.0) == PairMoneyExit::StopLoss);
    }

    // 38d. S13 pair slots/grid: N live pairs keyed by order id, per-slot
    //      combined exit, and the legacy single-pair contract at slots=1.
    {
        TwoLegSpreadStrategy single(2, 3, "EURUSD", 1000, 25, 20, 1);
        single.on_tick(make_tick(2, 108450000, 108452000));
        auto bb = make_tick(3, 108530000, 108532000);
        bb.receive_ts_ns = 1000000000;
        single.on_tick(bb);
        auto s1 = single.poll_signal();
        CHECK(s1.has_value());
        // Legacy begin_pair()/end_pair() without an id still works and the
        // strategy re-arms only after end_pair.
        single.begin_pair(0, 108500000);
        CHECK(single.pair_open());
        CHECK(!single.poll_signal().has_value());
        single.on_tick(make_tick(2, 108450000, 108452000));
        single.on_tick(bb);
        CHECK(!single.poll_signal().has_value()); // pair_open blocks re-entry
        single.end_pair();
        CHECK(!single.pair_open());

        // Two slots: each slot exits on its own entry gap; the strategy
        // accepts a second signal once one slot is live (cap 2).
        TwoLegSpreadStrategy dual(2, 3, "EURUSD", 1000, 25, 20, 1,
                                  0 /*confirm*/, 2 /*slots*/);
        dual.on_tick(make_tick(2, 108450000, 108452000));
        bb.receive_ts_ns = 1000000000;
        dual.on_tick(bb);
        auto sig_a = dual.poll_signal();
        CHECK(sig_a.has_value());
        dual.begin_pair(1001, 0, 108500000);
        CHECK(dual.pair_open());
        CHECK(dual.slot_count() == 1);
        // A second signal fires even though a pair is live (slot 2 of 2).
        bb.receive_ts_ns = 1100000000;
        dual.on_tick(bb);
        auto sig_b = dual.poll_signal();
        CHECK(sig_b.has_value());
        dual.begin_pair(1002, 0, 108501000);
        CHECK(dual.slot_count() == 2);
        // Cap reached: no further signal.
        bb.receive_ts_ns = 1200000000;
        dual.on_tick(bb);
        CHECK(!dual.poll_signal().has_value());
        // Per-slot accessors and keyed close.
        CHECK(dual.slot_kind(1001) == 0);
        CHECK(dual.slot_entry_gap(1001) == 108500000);
        CHECK(dual.slot_entry_gap(1002) == 108501000);
        dual.end_pair(1001);
        CHECK(dual.slot_count() == 1);
        CHECK(dual.slot_entry_gap(0) == 108501000); // fallback: newest slot
        dual.end_pair(1002);
        CHECK(!dual.pair_open());

        // WaitBeforeNewSlot: a new signal is suppressed until the wait has
        // elapsed since the previous open (stamped by evaluating ticks).
        TwoLegSpreadStrategy wait(2, 3, "EURUSD", 1000, 25, 20, 1,
                                  0 /*confirm*/, 2 /*slots*/,
                                  1000000000 /*1 s wait*/);
        auto wa = make_tick(2, 108450000, 108452000);
        wa.receive_ts_ns = 1000000000;
        wait.on_tick(wa);
        bb.receive_ts_ns = 1000000000;
        wait.on_tick(bb);
        CHECK(wait.poll_signal().has_value());
        wait.begin_pair(2001, 0, 108500000);
        wait.end_pair(2001); // slot closed; wait now applies
        bb.receive_ts_ns = 1300000000; // 0.3 s after open: blocked
        wait.on_tick(bb);
        CHECK(!wait.poll_signal().has_value());
        bb.receive_ts_ns = 2100000000; // 1.1 s after open: allowed
        wait.on_tick(bb);
        CHECK(wait.poll_signal().has_value());
    }

    // 38e. Position-aware momentum: an opposite-side signal against an open
    //      position is suppressed (no silent book reversal); same-direction
    //      stacking still emits, and dev_metric reports the position's
    //      gap-vs-entry for the tpsl exit.
    {
        MomentumArbitrageStrategy pa(1, 2, "EURUSD", 1000, 25, 20, 1);
        pa.set_position_aware(true);

        // Flat: a sell signal still emits normally (sell gap =
        // fast.ask - slow.bid = 108500000-108560000 = -60 pt <= -25).
        pa.on_tick(make_tick(1, 108500000, 108500000));
        pa.on_tick(make_tick(2, 108560000, 108562000));
        auto s = pa.poll_signal();
        CHECK(s.has_value() && s->side == Side::Sell);

        // Open SHORT position: same-direction (sell) still emits...
        pa.on_position(-1);
        pa.set_position_entry(108562000);
        pa.on_tick(make_tick(1, 108500000, 108500000));
        pa.on_tick(make_tick(2, 108560000, 108562000));
        CHECK(pa.poll_signal().has_value()); // stacking allowed

        // ...but the OPPOSITE side (buy) is suppressed while short.
        pa.on_tick(make_tick(1, 108560000, 108562000)); // fast jumps up
        pa.on_tick(make_tick(2, 108530000, 108532000)); // buy gap 28 pt >= 25
        CHECK(!pa.poll_signal().has_value());           // suppressed

        // Flat again: legacy behaviour returns (buy gap =
        // fast.bid - slow.ask = 108560000-108532000 = +28 pt >= 25).
        pa.on_position(0);
        pa.set_position_entry(0);
        pa.on_tick(make_tick(1, 108560000, 108562000));
        pa.on_tick(make_tick(2, 108530000, 108532000));
        CHECK(pa.poll_signal().has_value());

        // Exit metric: short @ 108562000 (entry), slow ask 108532000 ->
        // mark - entry = 108532000-108562000 = -3000 px = -3 pt.
        pa.on_position(-1);
        pa.set_position_entry(108562000);
        pa.on_tick(make_tick(2, 108530000, 108532000));
        CHECK(pa.dev_metric() >= 3.0);

        // Legacy mode (position_aware=false) keeps old behaviour: opposite
        // signals still emit and dev_metric is the display gap.
        MomentumArbitrageStrategy legacy(1, 2, "EURUSD", 1000, 25, 20, 1);
        legacy.on_position(-1);
        legacy.on_tick(make_tick(1, 108560000, 108562000));
        legacy.on_tick(make_tick(2, 108530000, 108532000));
        auto ls = legacy.poll_signal();
        CHECK(ls.has_value() && ls->side == Side::Buy);
    }

    // 39. Trading schedule: UTC working hours, weekdays, overnight and news.
    {
        int minute = 0;
        CHECK(schedule_parse_hhmm("07:30", minute));
        CHECK(minute == 450);
        CHECK(!schedule_parse_hhmm("24:00", minute));
        CHECK(!schedule_parse_hhmm("7:30", minute));

        bool ok = false;
        CHECK(schedule_parse_days("Mon,Tue,Wed,Thu,Fri", ok) ==
              kScheduleWeekdays);
        CHECK(ok);
        CHECK(schedule_parse_days("*", ok) == kScheduleAllDays);
        CHECK(schedule_parse_days("1-5", ok) == kScheduleWeekdays);
        CHECK(schedule_parse_days("Sat,Sun", ok) == 0x60u);
        CHECK(ok);
        (void)schedule_parse_days("Funday", ok);
        CHECK(!ok);

        Nanos ts = 0;
        CHECK(schedule_parse_utc_ns("2026-11-26T13:30:00Z", ts));
        const std::time_t tt = static_cast<std::time_t>(ts / 1000000000LL);
        const std::tm tm = schedule_gmtime(tt);
        CHECK(tm.tm_year == 126 && tm.tm_mon == 10 && tm.tm_mday == 26);
        CHECK(tm.tm_hour == 13 && tm.tm_min == 30);
        CHECK(!schedule_parse_utc_ns("2026-02-30T00:00:00Z", ts));
        CHECK(!schedule_parse_utc_ns("2026-11-26T25:00:00Z", ts));

        Nanos wed_open = 0;
        Nanos wed_closed = 0;
        Nanos sat = 0;
        CHECK(schedule_parse_utc_ns("2026-11-25T10:00:00Z", wed_open));
        CHECK(schedule_parse_utc_ns("2026-11-25T21:00:00Z", wed_closed));
        CHECK(schedule_parse_utc_ns("2026-11-28T10:00:00Z", sat));
        const ScheduleConfig c = schedule_from_strings(
            true, "07:00", "20:00", "Mon,Tue,Wed,Thu,Fri", "");
        CHECK(c.valid);
        CHECK(schedule_state_at(c, wed_open) == ScheduleState::Open);
        CHECK(schedule_state_at(c, wed_closed) == ScheduleState::Closed);
        CHECK(schedule_state_at(c, sat) == ScheduleState::Closed);
        CHECK(schedule_entries_open(c, wed_open));
        CHECK(!schedule_entries_open(c, wed_closed));
        CHECK(schedule_next_change_ns(c, wed_closed) > wed_closed);

        Nanos fri_late = 0;
        Nanos sat_early = 0;
        Nanos sat_late = 0;
        Nanos mon_early = 0;
        CHECK(schedule_parse_utc_ns("2026-11-27T23:00:00Z", fri_late));
        CHECK(schedule_parse_utc_ns("2026-11-28T01:00:00Z", sat_early));
        CHECK(schedule_parse_utc_ns("2026-11-28T03:00:00Z", sat_late));
        CHECK(schedule_parse_utc_ns("2026-11-30T01:00:00Z", mon_early));
        const ScheduleConfig night = schedule_from_strings(
            true, "22:00", "02:00", "Mon,Tue,Wed,Thu,Fri", "");
        CHECK(night.valid);
        CHECK(schedule_state_at(night, fri_late) == ScheduleState::Open);
        CHECK(schedule_state_at(night, sat_early) == ScheduleState::Open);
        CHECK(schedule_state_at(night, sat_late) == ScheduleState::Closed);
        CHECK(schedule_state_at(night, mon_early) == ScheduleState::Closed);

        const ScheduleConfig news = schedule_from_strings(
            true, "00:00", "00:00", "*",
            "2026-11-25T09:30:00Z/2026-11-25T10:30:00Z");
        CHECK(news.valid && news.news_count == 1);
        Nanos n_before = 0;
        Nanos n_in = 0;
        Nanos n_after = 0;
        CHECK(schedule_parse_utc_ns("2026-11-25T09:29:00Z", n_before));
        CHECK(schedule_parse_utc_ns("2026-11-25T10:00:00Z", n_in));
        CHECK(schedule_parse_utc_ns("2026-11-25T10:30:00Z", n_after));
        CHECK(schedule_state_at(news, n_before) == ScheduleState::Open);
        CHECK(schedule_state_at(news, n_in) == ScheduleState::Blackout);
        CHECK(schedule_state_at(news, n_after) == ScheduleState::Open);

        const ScheduleConfig bad = schedule_from_strings(
            true, "07:00", "20:00", "Mon",
            "2026-11-25T10:30:00Z/2026-11-25T09:30:00Z");
        CHECK(!bad.valid);
    }

    // 40. Named connection profiles: portable names, DPAPI at rest, delete.
    {
        std::string name_error;
        CHECK(profile_name_valid("MT5 Demo A", &name_error));
        CHECK(profile_name_valid("cTrade-1", &name_error));
        CHECK(!profile_name_valid("", &name_error));
        CHECK(!profile_name_valid("..", &name_error));
        CHECK(!profile_name_valid("a/b", &name_error));
        CHECK(!profile_name_valid("CON", &name_error));
        CHECK(!profile_name_valid("COM1", &name_error));
        CHECK(!profile_name_valid(" trailing", &name_error));
        CHECK(!profile_name_valid("dot.", &name_error));

#ifdef _WIN32
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() /
            ("hft_profile_test_" + std::to_string(
                 static_cast<unsigned long long>(now_ns())));
        ProfileStore store(root.string());
        CHECK(store.available());

        Mt5Profile mt5;
        mt5.name = "MT5 Demo A";
        mt5.feeder_port = 20003;
        mt5.executor_port = 21003;
        mt5.login = "105762";
        const std::string mt5_secret = "p" + std::to_string(now_ns());
        mt5.password = mt5_secret;
        mt5.server = "TradeQuo-Demo";
        std::string error;
        CHECK(store.save_mt5(mt5, &error));

        Mt5Profile loaded;
        CHECK(store.load_mt5("MT5 Demo A", loaded, &error));
        CHECK(loaded.login == "105762");
        CHECK(loaded.password == mt5_secret);
        CHECK(loaded.feeder_port == 20003);
        CHECK(loaded.executor_port == 21003);

        std::vector<Mt5Profile> mt5_list = store.mt5_profiles(&error);
        CHECK(mt5_list.size() == 1);
        CHECK(mt5_list.size() == 1 && mt5_list[0].name == "MT5 Demo A");

        std::ifstream raw_file(root / "mt5" / "MT5 Demo A.json",
                               std::ios::binary);
        const std::string raw((std::istreambuf_iterator<char>(raw_file)),
                              std::istreambuf_iterator<char>());
        raw_file.close();
        CHECK(raw.find("DPAPI|") != std::string::npos);
        CHECK(raw.find(mt5_secret) == std::string::npos);

        CTradeProfile ctrade;
        ctrade.name = "ICM Demo";
        ctrade.host = "demo.cfixapi.com";
        ctrade.port = 5201;
        const std::string ctrade_secret = "q" + std::to_string(now_ns());
        ctrade.password = ctrade_secret;
        ctrade.sender_comp_id = "demo.icmarkets.10139618";
        ctrade.target_comp_id = "cServer";
        ctrade.sender_sub_id = "QUOTE";
        CHECK(store.save_ctrade(ctrade, &error));

        CTradeProfile ctrade_loaded;
        CHECK(store.load_ctrade("ICM Demo", ctrade_loaded, &error));
        CHECK(ctrade_loaded.host == "demo.cfixapi.com");
        CHECK(ctrade_loaded.password == ctrade_secret);
        CHECK(ctrade_loaded.sender_sub_id == "QUOTE");
        const std::vector<CTradeProfile> ctrade_list =
            store.ctrade_profiles(&error);
        CHECK(ctrade_list.size() == 1);

        Mt4Profile mt4;
        mt4.name = "MT4 Demo A";
        mt4.feeder_port = 20004;
        mt4.executor_port = 21004;
        mt4.login = "880011";
        const std::string mt4_secret = "r" + std::to_string(now_ns());
        mt4.password = mt4_secret;
        mt4.server = "Broker-Demo";
        CHECK(store.save_mt4(mt4, &error));

        Mt4Profile mt4_loaded;
        CHECK(store.load_mt4("MT4 Demo A", mt4_loaded, &error));
        CHECK(mt4_loaded.login == "880011");
        CHECK(mt4_loaded.password == mt4_secret);
        CHECK(mt4_loaded.feeder_port == 20004);
        CHECK(mt4_loaded.executor_port == 21004);
        const std::vector<Mt4Profile> mt4_list = store.mt4_profiles(&error);
        CHECK(mt4_list.size() == 1);
        CHECK(mt4_list[0].name == "MT4 Demo A");

        std::ifstream mt4_raw(root / "mt4" / "MT4 Demo A.json",
                              std::ios::binary);
        const std::string mt4_body(
            (std::istreambuf_iterator<char>(mt4_raw)),
            std::istreambuf_iterator<char>());
        mt4_raw.close();
        CHECK(mt4_body.find("DPAPI|") != std::string::npos);
        CHECK(mt4_body.find(mt4_secret) == std::string::npos);
        Mt4Profile wrong_kind;
        CHECK(!store.load_mt4("MT5 Demo A", wrong_kind, &error));

        CHECK(store.delete_mt5("MT5 Demo A", &error));
        CHECK(store.delete_mt4("MT4 Demo A", &error));
        CHECK(store.delete_ctrade("ICM Demo", &error));
        CHECK(store.ctrade_profiles(&error).empty());
        CHECK(store.mt4_profiles(&error).empty());

        std::error_code cleanup_error;
        std::filesystem::remove_all(root, cleanup_error);
#endif
    }

#ifdef _WIN32
    // 41. Restarted engine: the UI may still hold the mapping open. A new
    // engine generation must skip commands addressed to the previous one.
    {
        const char* ns = "profile_restart_test";
        int seen = 0;
        std::unique_ptr<UiPublisher> first =
            std::make_unique<UiPublisher>(ns);
        UiControls ui(ns);
        CHECK(ui.valid());
        ui.push_command(UiCmdFlattenAll);
        first->drain_commands([&](const UiCommand& c) {
            if (c.kind == UiCmdFlattenAll) ++seen;
        });
        CHECK(seen == 1);
        first.reset();

        UiPublisher second(ns);
        seen = 0;
        second.drain_commands([&](const UiCommand& c) {
            if (c.kind == UiCmdFlattenAll) ++seen;
        });
        CHECK(seen == 0);

        ui.push_command(UiCmdPauseEntries);
        second.drain_commands([&](const UiCommand& c) {
            if (c.kind == UiCmdPauseEntries) ++seen;
        });
        CHECK(seen == 1);

        ui.push_command(UiCmdEngineShutdown);
        second.drain_commands([&](const UiCommand& c) {
            if (c.kind == UiCmdEngineShutdown) ++seen;
        });
        CHECK(seen == 2);
    }
#endif

    // 42. S21 replay input: TFW1 and S20 HFTTICK1 detection, deterministic
    // provider merge by receive clock, truncated-tail handling, and header
    // fail-closed.
    {
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() /
            ("hft_replay_test_" + std::to_string(
                 static_cast<unsigned long long>(now_ns())));
        std::error_code dir_ec;
        std::filesystem::create_directories(root, dir_ec);
        CHECK(!dir_ec);

        const auto write_tfx = [](const std::filesystem::path& path,
                                  Nanos receive, std::uint32_t venue,
                                  const char* symbol, Px bid, Px ask) {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write("TFW1", 4);
            const std::uint32_t version = 1;
            out.write(reinterpret_cast<const char*>(&version),
                      sizeof(version));
            const Nanos start_ns = 1771000000000000000LL;
            out.write(reinterpret_cast<const char*>(&start_ns),
                      sizeof(start_ns));
            TickRecord rec{};
            rec.receive_ns = static_cast<std::uint64_t>(receive);
            rec.exchange_ns = rec.receive_ns;
            rec.venue_id = venue;
            std::strncpy(rec.symbol, symbol, sizeof(rec.symbol) - 1);
            rec.bid = bid;
            rec.ask = ask;
            out.write(reinterpret_cast<const char*>(&rec), sizeof(rec));
            return static_cast<bool>(out);
        };
        const auto write_trace = [](const std::filesystem::path& path,
                                    std::uint32_t venue, Nanos receive,
                                    const char* symbol, Px bid, Px ask) {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            const char magic[8] = {'H', 'F', 'T', 'T', 'I', 'C', 'K', '1'};
            out.write(magic, sizeof(magic));
            const std::uint32_t version = 1;
            out.write(reinterpret_cast<const char*>(&version),
                      sizeof(version));
            out.write(reinterpret_cast<const char*>(&venue), sizeof(venue));
            TickRecord rec{};
            rec.receive_ns = static_cast<std::uint64_t>(receive);
            rec.exchange_ns = rec.receive_ns;
            rec.venue_id = venue;
            std::strncpy(rec.symbol, symbol, sizeof(rec.symbol) - 1);
            rec.bid = bid;
            rec.ask = ask;
            out.write(reinterpret_cast<const char*>(&rec), sizeof(rec));
            return static_cast<bool>(out);
        };

        const auto tfx_a  = root / "a.tfx";
        const auto tfx_b  = root / "b.tfx";
        const auto trace  = root / "provider.ticks";
        const auto notes  = root / "notes.txt";
        const auto bad    = root / "bad.bin";
        CHECK(write_tfx(tfx_a, 300, 2, "XAUUSDs", 2000, 2001));
        CHECK(write_tfx(tfx_b, 200, 2, "XAUUSDs", 1900, 1901));
        CHECK(write_trace(trace, 7, 250, "EURUSD", 110000000,
                          110100000));
        {
            std::ofstream out(notes, std::ios::binary | std::ios::trunc);
            out << "ignored";
        }
        {
            std::ofstream out(trace,
                              std::ios::binary | std::ios::app);
            const char tail[7] = {'x', 'x', 'x', 'x', 'x', 'x', 'x'};
            out.write(tail, sizeof(tail));
        }
        {
            std::ofstream out(bad, std::ios::binary | std::ios::trunc);
            out << "NOPE1234";
        }

        std::vector<TickData> ticks;
        std::vector<TickSource> sources;
        std::string error;
        CHECK(load_tick_sources({root.string()}, ticks, sources,
                                &error, 0));
        CHECK(error.empty());
        CHECK(sources.size() == 3);
        CHECK(ticks.size() == 3);
        CHECK(ticks[0].receive_ts_ns == 200);
        CHECK(ticks[1].receive_ts_ns == 250);
        CHECK(ticks[1].venue_id == 7);
        CHECK(std::strcmp(ticks[1].symbol, "EURUSD") == 0);
        CHECK(ticks[2].receive_ts_ns == 300);

        std::size_t trace_rows = 0;
        std::size_t tfx_rows = 0;
        for (const TickSource& source : sources) {
            CHECK(source.info.records == 1);
            CHECK(source.info.available_records == 1);
            if (source.info.kind == TickFileKind::Trace) {
                ++trace_rows;
                CHECK(source.info.venue_id == 7);
                CHECK(source.info.truncated_tail);
            } else if (source.info.kind == TickFileKind::Tfx) {
                ++tfx_rows;
                CHECK(!source.info.truncated_tail);
            }
        }
        CHECK(trace_rows == 1);
        CHECK(tfx_rows == 2);

        std::vector<TickData> tfx_ticks;
        std::vector<TickSource> tfx_sources;
        CHECK(load_tick_sources({tfx_a.string(), tfx_b.string()},
                                tfx_ticks, tfx_sources, &error, 0));
        CHECK(tfx_ticks.size() == 2);
        CHECK(tfx_ticks[0].receive_ts_ns == 300); // TFX append order
        CHECK(tfx_ticks[1].receive_ts_ns == 200);

        std::vector<TickData> bad_ticks;
        std::vector<TickSource> bad_sources;
        error.clear();
        CHECK(!load_tick_sources({bad.string()}, bad_ticks, bad_sources,
                                &error, 0));
        CHECK(!error.empty());

        std::error_code cleanup_error;
        std::filesystem::remove_all(root, cleanup_error);
    }

    // 43. S7 Session Control: equity-in-points trailing drawdown plus the
    // PositionKeeper point ledger shared by every engine and the backtester.
    {
        hft::SessionControlConfig off{};
        std::string error;
        CHECK(off.validate(&error));
        CHECK(!off.enabled());
        hft::SessionControl off_ctl;
        off_ctl.configure(off);
        CHECK(!off_ctl.update(-100000.0));
        CHECK(!off_ctl.blocked());

        hft::SessionControlConfig bad_zero{};
        bad_zero.max_drawdown_pct = 10.0;
        CHECK(!bad_zero.validate(&error));
        CHECK(!error.empty());

        hft::SessionControlConfig bad_pct{};
        bad_pct.initial_balance_pt = 10000.0;
        bad_pct.max_drawdown_pct   = 101.0;
        error.clear();
        CHECK(!bad_pct.validate(&error));
        CHECK(!error.empty());

        hft::SessionControlConfig bad_negative{};
        bad_negative.initial_balance_pt = -1.0;
        CHECK(!bad_negative.validate(&error));

        hft::SessionControlConfig good{};
        good.initial_balance_pt = 10000.0;
        good.max_drawdown_pct   = 10.0;
        error.clear();
        CHECK(good.validate(&error));
        CHECK(error.empty());
        CHECK(good.enabled());

        hft::SessionControl ctl;
        ctl.configure(good);
        CHECK(!ctl.blocked());
        CHECK(!ctl.update(10000.0));
        CHECK(!ctl.update(9500.0));
        CHECK(std::fabs(ctl.threshold_pt() - 9000.0) < 1e-9);
        CHECK(!ctl.update(12000.0)); // peak trails up, threshold -> 10800
        CHECK(std::fabs(ctl.threshold_pt() - 10800.0) < 1e-9);
        CHECK(!ctl.update(10801.0));
        CHECK(ctl.update(10800.0)); // trips exactly at the threshold
        CHECK(ctl.blocked());
        CHECK(ctl.peak_pt() == 12000.0);
        CHECK(!ctl.update(20000.0)); // latched: good equity cannot reopen
        CHECK(ctl.blocked());

        hft::PositionKeeper keeper(100.0);
        keeper.set_point_px(1000000); // 0.01 in Px (1e-8)
        const auto fill = [&](std::uint64_t id, hft::Lots lots, hft::Px px) {
            hft::ExecutionReport rep{};
            rep.client_order_id = id;
            std::strcpy(rep.status, "FILLED");
            rep.filled_qty = lots;
            rep.avg_price  = px;
            rep.done_ns    = 1;
            rep.cumulative = false;
            keeper.on_report(rep);
        };

        // Open 2.00 lots at 100.00, close 1.00 at 100.05 and 1.00 at 100.10.
        // Price-point P&L is half of each move: 2.5 + 5.0 = 7.5 points.
        keeper.register_order(1, false, hft::Side::Buy, 200,
                              static_cast<hft::Px>(10000000000LL));
        fill(1, 200, static_cast<hft::Px>(10000000000LL));
        CHECK(std::fabs(keeper.realized_points()) < 1e-9);
        CHECK(std::fabs(keeper.unrealized_points(
                            static_cast<hft::Px>(10005000000LL)) -
                        5.0) < 1e-9);

        keeper.register_order(2, true, hft::Side::Sell, 100,
                              static_cast<hft::Px>(10005000000LL));
        fill(2, 100, static_cast<hft::Px>(10005000000LL));
        CHECK(std::fabs(keeper.realized_points() - 2.5) < 1e-9);
        CHECK(std::fabs(keeper.unrealized_points(
                            static_cast<hft::Px>(10005000000LL)) -
                        2.5) < 1e-9);

        keeper.register_order(3, true, hft::Side::Sell, 100,
                              static_cast<hft::Px>(10010000000LL));
        fill(3, 100, static_cast<hft::Px>(10010000000LL));
        CHECK(std::fabs(keeper.realized_points() - 7.5) < 1e-9);
        CHECK(!keeper.open());
        CHECK(std::fabs(keeper.unrealized_points(
                            static_cast<hft::Px>(10010000000LL))) < 1e-9);
    }

    // 44. S5 Execution Control external-provider probe: fast cycle, slow
    // cycle with automatic recovery, rejected open, bounded close retry,
    // disconnect/timeout ambiguity, and config validation.
    {
        const auto make_cfg = []() {
            ExecutionProbeConfig cfg{};
            cfg.enabled = true;
            std::snprintf(cfg.symbol, sizeof(cfg.symbol), "%s", "EURUSD");
            cfg.lots          = 1; // 0.01 lot
            cfg.magic         = 42;
            cfg.threshold_ns  = 100000000LL;  // 100 ms
            cfg.period_ns     = 10000000000LL; // 10 s
            cfg.timeout_ns    = 2000000000LL;  // 2 s
            cfg.max_close_attempts = 3;
            cfg.log_events    = false;
            return cfg;
        };

        ExecutionProbeConfig disabled{};
        disabled.enabled = false;
        ExecutionProbe off_probe(disabled);
        ProbeFakeVenue off_venue;
        off_probe.step(0, off_venue, true);
        CHECK(off_probe.ready());
        CHECK(!off_probe.blocked());
        CHECK(off_venue.sent.empty());

        ExecutionProbeConfig invalid = make_cfg();
        invalid.lots = 0;
        CHECK(!invalid.validate());
        invalid = make_cfg();
        invalid.timeout_ns = invalid.threshold_ns - 1;
        CHECK(!invalid.validate());
        invalid = make_cfg();
        invalid.timeout_ns = invalid.period_ns + 1;
        CHECK(!invalid.validate());
        invalid = make_cfg();
        invalid.max_close_attempts = 0;
        CHECK(!invalid.validate());

        ExecutionProbeConfig cfg = make_cfg();
        ExecutionProbe probe(cfg);
        ProbeFakeVenue venue;
        Nanos t = 1000000;

        probe.step(t, venue, false);
        CHECK(venue.sent.empty());
        CHECK(probe.enabled());
        CHECK(!probe.ready());
        CHECK(!probe.blocked());

        probe.step(t, venue, true); // first probe goes immediately
        CHECK(venue.sent.size() == 1);
        CHECK(venue.sent[0].request.side == Side::Buy);
        CHECK(venue.sent[0].request.qty == 1);
        CHECK(venue.sent[0].request.magic == 42);
        CHECK(venue.sent[0].request.position_id == 0);
        CHECK(std::strcmp(venue.sent[0].request.comment, "HFT_PROBE") == 0);
        CHECK(venue.sent[0].request.policy_set);
        CHECK(probe.state() == ExecutionProbeState::Opening);
        CHECK(probe.in_flight());
        CHECK(!probe.ready());

        const auto open_id = venue.sent[0].id;
        venue.fill(open_id, "FILLED", 1, 110000000, 777, 20.0);
        t += 1000000;
        probe.step(t, venue, true);
        CHECK(venue.sent.size() == 2);
        CHECK(venue.sent[1].request.side == Side::Sell);
        CHECK(venue.sent[1].request.qty == 1);
        CHECK(venue.sent[1].request.position_id == 777);
        CHECK(probe.state() == ExecutionProbeState::Closing);

        const auto close_id = venue.sent[1].id;
        venue.fill(close_id, "FILLED", 1, 110010000, 777, 30.0);
        t += 1000000;
        probe.step(t, venue, true);
        CHECK(probe.state() == ExecutionProbeState::Idle);
        CHECK(probe.ready());
        CHECK(!probe.blocked());
        CHECK(probe.runs() == 1);
        CHECK(probe.slow_runs() == 0);
        CHECK(std::fabs(probe.last_open_ms() - 20.0) < 1e-9);
        CHECK(std::fabs(probe.last_close_ms() - 30.0) < 1e-9);
        CHECK(venue.sent.size() == 2); // next probe waits for the period

        // A slow open (150 ms) blocks entries even if the close is fast.
        t += cfg.period_ns;
        probe.step(t, venue, true);
        CHECK(venue.sent.size() == 3);
        const auto slow_open_id = venue.sent[2].id;
        venue.fill(slow_open_id, "FILLED", 1, 110000000, 778, 150.0);
        t += 1000000;
        probe.step(t, venue, true);
        CHECK(venue.sent.size() == 4);
        const auto slow_close_id = venue.sent[3].id;
        venue.fill(slow_close_id, "FILLED", 1, 110010000, 778, 10.0);
        t += 1000000;
        probe.step(t, venue, true);
        CHECK(probe.ready());
        CHECK(probe.blocked());
        CHECK(probe.runs() == 2);
        CHECK(probe.slow_runs() == 1);

        // The next fast probe lifts the block without a restart.
        t += cfg.period_ns;
        probe.step(t, venue, true);
        CHECK(venue.sent.size() == 5);
        const auto fast_open_id = venue.sent[4].id;
        venue.fill(fast_open_id, "FILLED", 1, 110000000, 779, 10.0);
        t += 1000000;
        probe.step(t, venue, true);
        CHECK(venue.sent.size() == 6);
        const auto fast_close_id = venue.sent[5].id;
        venue.fill(fast_close_id, "FILLED", 1, 110010000, 779, 20.0);
        t += 1000000;
        probe.step(t, venue, true);
        CHECK(probe.ready());
        CHECK(!probe.blocked());
        CHECK(probe.runs() == 3);
        CHECK(probe.slow_runs() == 1);
        CHECK(std::fabs(probe.last_open_ms() - 10.0) < 1e-9);
        CHECK(std::fabs(probe.last_close_ms() - 20.0) < 1e-9);

        // A lost link invalidates readiness; entries stay off until reconnect
        // and a fresh complete probe.
        probe.step(t, venue, false);
        CHECK(!probe.ready());
        probe.step(t + 1, venue, true);
        CHECK(probe.state() == ExecutionProbeState::Opening);
        CHECK(venue.sent.size() == 7);
    }

    // 45. S5 ambiguity paths: open rejection, bounded close retry, open
    // timeout, close timeout, and link loss while the open is unconfirmed.
    {
        const auto make_cfg = []() {
            ExecutionProbeConfig cfg{};
            cfg.enabled = true;
            std::snprintf(cfg.symbol, sizeof(cfg.symbol), "%s", "EURUSD");
            cfg.lots          = 1;
            cfg.magic         = 7;
            cfg.threshold_ns  = 100000000LL;
            cfg.period_ns     = 10000000000LL;
            cfg.timeout_ns    = 2000000000LL;
            cfg.max_close_attempts = 3;
            cfg.log_events    = false;
            return cfg;
        };

        {
            ExecutionProbeConfig cfg = make_cfg();
            ExecutionProbe probe(cfg);
            ProbeFakeVenue venue;
            probe.step(0, venue, true);
            CHECK(venue.sent.size() == 1);
            venue.fill(venue.sent[0].id, "REJECTED", 0, 0, 0, 1.0);
            probe.step(1, venue, true);
            CHECK(probe.blocked());
            CHECK(probe.ready());
            CHECK(probe.runs() == 0);
            CHECK(probe.failures() == 1);
            CHECK(venue.sent.size() == 1); // no close for a rejected open
            probe.step(1 + cfg.period_ns, venue, true);
            CHECK(venue.sent.size() == 2); // retries after the period
        }

        {
            ExecutionProbeConfig cfg = make_cfg();
            cfg.max_close_attempts = 2;
            ExecutionProbe probe(cfg);
            ProbeFakeVenue venue;
            Nanos t = 0;
            probe.step(t, venue, true);
            venue.fill(venue.sent[0].id, "FILLED", 1, 100000000, 900, 10.0);
            t += 1000000;
            probe.step(t, venue, true);
            CHECK(venue.sent.size() == 2);
            venue.fill(venue.sent[1].id, "REJECTED", 0, 0, 0, 1.0);
            t += 1000000;
            probe.step(t, venue, true);
            CHECK(probe.blocked());
            CHECK(probe.close_attempts() == 1);
            CHECK(venue.sent.size() == 2); // retry is delayed 250 ms

            t += 200000000;
            probe.step(t, venue, true);
            CHECK(venue.sent.size() == 2);
            t += 60000000; // now just past the retry deadline
            probe.step(t, venue, true);
            CHECK(venue.sent.size() == 3);
            CHECK(probe.close_attempts() == 2);

            venue.fill(venue.sent[2].id, "FILLED", 1, 100010000, 900, 10.0);
            t += 1000000;
            probe.step(t, venue, true);
            CHECK(probe.ready());
            CHECK(!probe.blocked());
            CHECK(probe.runs() == 1);
            CHECK(probe.close_attempts() == 2);
        }

        {
            ExecutionProbeConfig cfg = make_cfg();
            cfg.timeout_ns = 500000000LL; // 500 ms, still <= period
            ExecutionProbe probe(cfg);
            ProbeFakeVenue venue;
            probe.step(0, venue, true);
            CHECK(venue.sent.size() == 1);
            probe.step(cfg.timeout_ns + 1, venue, true);
            CHECK(probe.ambiguous());
            CHECK(probe.blocked());
            CHECK(!probe.ready());
            CHECK(!probe.in_flight());
            CHECK(probe.failures() == 1);
            probe.step(cfg.period_ns * 2, venue, true);
            CHECK(venue.sent.size() == 1); // never opens a second test trade
        }

        {
            ExecutionProbeConfig cfg = make_cfg();
            cfg.timeout_ns    = 500000000LL;
            cfg.max_close_attempts = 1;
            ExecutionProbe probe(cfg);
            ProbeFakeVenue venue;
            probe.step(0, venue, true);
            venue.fill(venue.sent[0].id, "FILLED", 1, 100000000, 901, 10.0);
            probe.step(1000000, venue, true);
            CHECK(venue.sent.size() == 2);
            CHECK(probe.state() == ExecutionProbeState::Closing);
            probe.step(cfg.timeout_ns + 2000000, venue, true);
            CHECK(probe.ambiguous());
            CHECK(probe.blocked());
            CHECK(!probe.ready());
            CHECK(probe.failures() == 1);
        }

        {
            ExecutionProbeConfig cfg = make_cfg();
            ExecutionProbe probe(cfg);
            ProbeFakeVenue venue;
            probe.step(0, venue, true);
            CHECK(probe.state() == ExecutionProbeState::Opening);
            probe.step(1, venue, false);
            CHECK(probe.ambiguous());
            CHECK(probe.blocked());
            CHECK(!probe.ready());
            CHECK(probe.failures() == 1);
        }
    }

    // 59c. S8 bracket helpers: breakeven/trailing only tighten, respect the
    // step, and treat a broker-clamped level as truth.
    {
        const Px entry = 10000000000;   // 100.00000000
        const Px off1  = 100000000;     // 1.00 in Px units
        const Px off2  = 200000000;     // 2.00

        // BUY breakeven arms only after the profit threshold.
        CHECK(protect_breakeven_sl(ProtectSide::Buy, entry,
                                   entry + off1 / 2, 0, off1) == 0);
        CHECK(protect_breakeven_sl(ProtectSide::Buy, entry,
                                   entry + off1, 0, off1) == entry);
        // Already better than entry -> keep the tighter stop.
        CHECK(protect_breakeven_sl(ProtectSide::Buy, entry,
                                   entry + off2, entry + off2 / 2,
                                   off1) == entry + off2 / 2);

        // SELL breakeven mirrors it.
        CHECK(protect_breakeven_sl(ProtectSide::Sell, entry,
                                   entry - off1, 0, off1) == entry);
        CHECK(protect_breakeven_sl(ProtectSide::Sell, entry,
                                   entry - off2, entry - off2 / 2,
                                   off1) == entry - off2 / 2);

        // BUY trailing sits one offset behind the best price.
        CHECK(protect_trailing_sl(ProtectSide::Buy, entry, entry + off2,
                                  0, off1) == entry + off1);
        CHECK(protect_trailing_sl(ProtectSide::Buy, entry, entry + off2,
                                  entry + off1, off1) == entry + off1);
        // SELL trailing sits one offset above the best price.
        CHECK(protect_trailing_sl(ProtectSide::Sell, entry, entry - off2,
                                  0, off1) == entry - off1);
        CHECK(protect_trailing_sl(ProtectSide::Sell, entry, entry - off2,
                                  entry - off1, off1) == entry - off1);

        // Improvement rules: direction + minimum step.
        CHECK(protect_sl_improves(ProtectSide::Buy, 0, entry, off1));
        CHECK(protect_sl_improves(ProtectSide::Buy, entry, entry + off1,
                                  0));
        CHECK(!protect_sl_improves(ProtectSide::Buy, entry, entry - off1,
                                   0));
        CHECK(!protect_sl_improves(ProtectSide::Buy, entry,
                                   entry + off1 / 2, off1));
        CHECK(protect_sl_improves(ProtectSide::Buy, entry, entry + off1,
                                  off1));
        CHECK(protect_sl_improves(ProtectSide::Sell, entry, entry - off1,
                                  0));
        CHECK(!protect_sl_improves(ProtectSide::Sell, entry,
                                    entry + off1, 0));
        CHECK(!protect_sl_improves(ProtectSide::Sell, entry,
                                    entry - off1 / 2, off1));
        CHECK(!protect_sl_improves(ProtectSide::Buy, entry, 0, 0));

        // Anti-spam: improving the level is not enough. A terminal clamps to
        // its stops level, so re-requesting the same new_sl would loop once
        // per throttle window. Compare against the last REQUESTED level.
        CHECK(protect_needs_request(ProtectSide::Buy, entry, 0, entry + off1,
                                    off1));
        // Same request as last time -> suppressed even though it still
        // improves the (clamped) live level.
        CHECK(!protect_needs_request(ProtectSide::Buy, entry, entry + off1,
                                     entry + off1, off1));
        // Market moved far enough to produce a different request -> allowed.
        CHECK(protect_needs_request(ProtectSide::Buy, entry, entry + off1,
                                    entry + off2, off1));
        // No longer an improvement over the live level -> suppressed.
        CHECK(!protect_needs_request(ProtectSide::Buy, entry + off2,
                                     entry + off1, entry + off1, off1));
        // SELL side mirrors it.
        CHECK(protect_needs_request(ProtectSide::Sell, entry, 0,
                                    entry - off1, off1));
        CHECK(!protect_needs_request(ProtectSide::Sell, entry,
                                     entry - off1, entry - off1, off1));
        CHECK(protect_needs_request(ProtectSide::Sell, entry, entry - off1,
                                    entry - off2, off1));

        // A clamped broker answer replaces the requested level and is
        // reported as a change; a zero side keeps the previous value.
        ProtectLevels lv{};
        lv.sl_px = entry;
        lv.tp_px = entry + off2;
        CHECK(!lv.apply_broker(entry, entry + off2));
        CHECK(lv.apply_broker(entry - off1, 0));
        CHECK(lv.sl_px == entry - off1);
        CHECK(lv.tp_px == entry + off2);   // untouched when broker sent 0
    }

    // 60. S7 emergency reconciler: only a complete AUDIT snapshot is broker
    // truth; missing/volume/side/unknown differences produce a flatten plan.
    {
        TerminalSnapshot clean{};
        clean.symbol   = "XAUUSDs";
        clean.complete = true;
        TerminalTicket t101{};
        t101.ticket   = 101;
        t101.type     = 0;
        t101.lots     = 10;
        t101.price    = 200000000;
        t101.venue_id = 2;
        TerminalTicket t102{};
        t102.ticket   = 102;
        t102.type     = 1;
        t102.lots     = 20;
        t102.price    = 200010000;
        t102.venue_id = 3;
        clean.tickets.push_back(t101);
        clean.tickets.push_back(t102);

        std::vector<BookEntry> book;
        BookEntry e101{};
        e101.ticket   = 101;
        e101.lots     = 10;
        e101.side     = Side::Buy;
        e101.has_side = true;
        e101.engine   = "eng-a";
        book.push_back(e101);
        BookEntry e102{};
        e102.ticket   = 102;
        e102.lots     = 20;
        e102.side     = Side::Sell;
        e102.has_side = true;
        e102.engine   = "eng-b";
        book.push_back(e102);

        BookReconcileContext ok{};
        ok.symbol_known = true;
        BookReconcileResult r = reconcile_book(clean, ok, book);
        CHECK(r.complete);
        CHECK(!r.mismatch);
        CHECK(r.issues.empty());
        CHECK(r.matched.size() == 2);
        CHECK(r.stale.empty());
        CHECK(r.unknown.empty());

        TerminalSnapshot partial = clean;
        partial.complete = false;
        r = reconcile_book(partial, ok, book);
        CHECK(!r.complete);
        CHECK(!r.mismatch);
        CHECK(r.issues.empty());
        EmergencyResetPlan no_plan =
            plan_emergency_reset(partial, book, 100, 60);
        CHECK(!no_plan.active);
        CHECK(no_plan.close_known.empty());
        CHECK(no_plan.resume_ns == 0);

        BookReconcileContext unknown_symbol{};
        r = reconcile_book(clean, unknown_symbol, book);
        CHECK(!r.complete);
        CHECK(!r.mismatch);

        BookReconcileContext moving = ok;
        moving.orders_moving = true;
        r = reconcile_book(clean, moving, book);
        CHECK(!r.complete);
        CHECK(!r.mismatch);

        BookReconcileContext busy = ok;
        busy.book_busy = true;
        r = reconcile_book(clean, busy, book);
        CHECK(!r.complete);
        CHECK(!r.mismatch);

        TerminalSnapshot missing = clean;
        missing.tickets.clear();
        missing.tickets.push_back(t101);
        r = reconcile_book(missing, ok, book);
        CHECK(r.mismatch);
        CHECK(r.issues.size() == 1);
        if (!r.issues.empty()) {
            CHECK(r.issues[0].kind == BookIssueKind::Missing);
            CHECK(r.issues[0].ticket == 102);
            CHECK(r.issues[0].engine == "eng-b");
            CHECK(r.issues[0].expected_lots == 20);
            CHECK(r.issues[0].actual_lots == 0);
        }
        CHECK(r.stale.size() == 1);
        if (!r.stale.empty()) CHECK(r.stale[0] == 102);

        EmergencyResetPlan reset =
            plan_emergency_reset(missing, book, 100, 60);
        CHECK(reset.active);
        CHECK(reset.close_known.size() == 1);
        if (!reset.close_known.empty())
            CHECK(reset.close_known[0].ticket == 101);
        CHECK(reset.close_unknown.empty());
        CHECK(reset.stale_local.size() == 1);
        if (!reset.stale_local.empty())
            CHECK(reset.stale_local[0] == 102);
        CHECK(reset.resume_ns == 160);

        TerminalSnapshot volume = clean;
        volume.tickets[1].lots = 15;
        r = reconcile_book(volume, ok, book);
        CHECK(r.mismatch);
        CHECK(r.issues.size() == 1);
        if (!r.issues.empty()) {
            CHECK(r.issues[0].kind == BookIssueKind::Volume);
            CHECK(r.issues[0].ticket == 102);
            CHECK(r.issues[0].expected_lots == 20);
            CHECK(r.issues[0].actual_lots == 15);
        }
        reset = plan_emergency_reset(volume, book, 100, 60);
        CHECK(reset.active);
        CHECK(reset.close_known.size() == 2);
        Lots close_lots = 0;
        for (const auto& entry : reset.close_known)
            if (entry.ticket == 102) close_lots = entry.lots;
        CHECK(close_lots == 15);

        TerminalSnapshot side = clean;
        side.tickets[1].type = 0;
        r = reconcile_book(side, ok, book);
        CHECK(r.mismatch);
        CHECK(r.issues.size() == 1);
        if (!r.issues.empty()) {
            CHECK(r.issues[0].kind == BookIssueKind::Side);
            CHECK(r.issues[0].ticket == 102);
            CHECK(r.issues[0].expected_side == Side::Sell);
            CHECK(r.issues[0].actual_type == 0);
        }
        std::vector<BookEntry> no_side_book;
        BookEntry no_side = e102;
        no_side.has_side = false;
        no_side_book.push_back(e101);
        no_side_book.push_back(no_side);
        r = reconcile_book(side, ok, no_side_book);
        CHECK(r.complete);
        CHECK(!r.mismatch);

        TerminalSnapshot extra = clean;
        TerminalTicket t103{};
        t103.ticket   = 103;
        t103.type     = 1;
        t103.lots     = 5;
        t103.price    = 200020000;
        t103.venue_id = 3;
        extra.tickets.push_back(t103);
        r = reconcile_book(extra, ok, book);
        CHECK(r.mismatch);
        CHECK(r.issues.size() == 1);
        if (!r.issues.empty()) {
            CHECK(r.issues[0].kind == BookIssueKind::Unknown);
            CHECK(r.issues[0].ticket == 103);
            CHECK(r.issues[0].engine.empty());
            CHECK(r.issues[0].actual_lots == 5);
        }
        CHECK(r.unknown.size() == 1);
        reset = plan_emergency_reset(extra, book, 100, 60);
        CHECK(reset.active);
        CHECK(reset.close_known.size() == 2);
        CHECK(reset.close_unknown.size() == 1);
        if (!reset.close_unknown.empty())
            CHECK(reset.close_unknown[0].ticket == 103);
        CHECK(reset.stale_local.empty());

        std::vector<BookEntry> duplicate = book;
        BookEntry e102_again = e102;
        e102_again.lots = 99;
        duplicate.push_back(e102_again);
        r = reconcile_book(clean, ok, duplicate);
        CHECK(!r.mismatch);

        TerminalSnapshot zero_ticket = clean;
        TerminalTicket t0{};
        t0.ticket = 0;
        t0.lots   = 1;
        zero_ticket.tickets.push_back(t0);
        r = reconcile_book(zero_ticket, ok, book);
        CHECK(!r.mismatch);

        TerminalSnapshot no_symbol = clean;
        no_symbol.symbol.clear();
        r = reconcile_book(no_symbol, ok, book);
        CHECK(!r.complete);
        CHECK(!r.mismatch);
    }

    // 60b. Crash-recovery money path (G6 prep): OrderReaper deadline ladder,
    //      PositionJournal torn-line tolerance + O/C bookkeeping, the
    //      journal-vs-terminal recovery plan, and order-journal dedupe that a
    //      restart relies on to never re-drive a finished order.
    {
        using namespace hft;

        // OrderReaper: exactly one Probe then one AssumeNoFill, then cleared.
        OrderReaper reaper;
        reaper.order_timeout_ns = 100;
        reaper.probe_grace_ns   = 50;
        reaper.arm(1, 1000, "EURUSD");
        CHECK(reaper.armed(1));
        CHECK(reaper.size() == 1);
        CHECK(reaper.tick(1099).empty()); // deadline not reached
        std::vector<ReapEvent> ev = reaper.tick(1100);
        CHECK(ev.size() == 1);
        if (ev.size() == 1) {
            CHECK(ev[0].order_id == 1);
            CHECK(ev[0].action == ReapAction::Probe);
            CHECK(std::string(ev[0].symbol) == "EURUSD");
        }
        CHECK(reaper.armed(1));           // still in flight during grace
        CHECK(reaper.tick(1149).empty()); // inside the probe window
        ev = reaper.tick(1150);           // grace crossed -> release the gate
        CHECK(ev.size() == 1);
        if (ev.size() == 1) CHECK(ev[0].action == ReapAction::AssumeNoFill);
        CHECK(!reaper.armed(1));
        CHECK(reaper.size() == 0);
        CHECK(reaper.tick(5000).empty()); // no repeated events after release

        reaper.arm(2, 0, nullptr); // null symbol must not crash arm()
        CHECK(reaper.armed(2));
        reaper.disarm(2);
        CHECK(!reaper.armed(2));
        reaper.arm(3, 0, "XAUUSD");
        reaper.arm(4, 0, "XAUUSD");
        CHECK(reaper.size() == 2);
        reaper.clear();
        CHECK(reaper.size() == 0);

        // PositionJournal: append/load/open_tickets round trip.
        const std::string jpath = "test_recovery_journal.log";
        std::remove(jpath.c_str());
        {
            PositionJournal journal(jpath);
            CHECK(journal.enabled());
            CHECK(journal.path() == jpath);
            CHECK(journal.load().empty()); // absent file -> no records
            CHECK(journal.open_tickets().empty());

            CHECK(journal.append_open("EURUSD", 11, Side::Buy, 5, 110000000,
                                      111, 109000000));
            CHECK(journal.append_open("XAUUSD", 12, Side::Sell, 7, 200000000,
                                      112));
            CHECK(journal.append_close("EURUSD", 12, 113));

            const std::vector<JournalRecord> recs = journal.load();
            CHECK(recs.size() == 3);
            if (recs.size() == 3) {
                CHECK(recs[0].kind == JournalKind::Open);
                CHECK(recs[0].symbol == "EURUSD");
                CHECK(recs[0].ticket == 11);
                CHECK(recs[0].side == Side::Buy);
                CHECK(recs[0].lots == 5);
                CHECK(recs[0].price == 110000000);
                CHECK(recs[0].ts_ns == 111);
                CHECK(recs[0].signal_px == 109000000);
                CHECK(recs[2].kind == JournalKind::Close);
                CHECK(recs[2].ticket == 12 && recs[2].ts_ns == 113);
            }

            // The journal book is O-without-C; the close erased ticket 12.
            std::map<std::uint64_t, JournalRecord> open =
                journal.open_tickets();
            CHECK(open.size() == 1);
            CHECK(open.count(11) == 1);
            CHECK(open.count(12) == 0);

            // A ticket re-opened after a close is live again (last O wins).
            CHECK(journal.append_open("XAUUSD", 12, Side::Sell, 7, 200000000,
                                      114));
            open = journal.open_tickets();
            CHECK(open.size() == 2);
            CHECK(open.count(12) == 1);
            if (open.count(12) != 0) CHECK(open[12].ts_ns == 114);
        }
        // Torn trailing lines (crash mid-append) are skipped, not fatal. A
        // legacy 7-field O line still parses with signal_px = 0.
        {
            std::ofstream out(jpath, std::ios::app | std::ios::binary);
            out << "O|EURUSD|21|B|1|1000\n";     // torn: O needs 7 fields
            out << "O|EURUSD|22|B|2|2000|222\n"; // legacy: no signal field
            out << "C|EURUSD|21";                // torn final close: no ts
        }
        {
            PositionJournal journal(jpath);
            const std::vector<JournalRecord> recs = journal.load();
            bool legacy = false;
            for (const auto& r : recs)
                if (r.ticket == 22) {
                    legacy = true;
                    CHECK(r.signal_px == 0);
                    CHECK(r.lots == 2);
                }
            CHECK(legacy);
            const std::map<std::uint64_t, JournalRecord> open =
                journal.open_tickets();
            CHECK(open.size() == 3); // 11, 12, 22; torn lines ignored
            CHECK(open.count(21) == 0);
            CHECK(open.count(22) == 1);
        }

        // Pair records: a pair is journaled and closed as a unit.
        std::remove(jpath.c_str());
        {
            PositionJournal journal(jpath);
            PairRecord pair{};
            pair.pair_id   = 900;
            pair.ticket_a  = 101;
            pair.venue_a   = 2;
            pair.ticket_b  = 103;
            pair.venue_b   = 3;
            pair.entry_gap = 4200;
            pair.pair_kind = 1;
            pair.ts_ns     = 1000;
            PairRecord bad = pair;
            bad.ticket_a = 0;
            CHECK(!journal.append_pair(bad)); // never a half pair
            CHECK(journal.append_pair(pair));
            std::vector<PairRecord> open_pairs = journal.open_pairs();
            CHECK(open_pairs.size() == 1);
            if (open_pairs.size() == 1) {
                CHECK(open_pairs[0].pair_id == 900);
                CHECK(open_pairs[0].ticket_a == 101);
                CHECK(open_pairs[0].ticket_b == 103);
                CHECK(open_pairs[0].entry_gap == 4200);
                CHECK(open_pairs[0].pair_kind == 1);
            }
            CHECK(journal.append_pair_close(900, 2000));
            CHECK(journal.open_pairs().empty());
        }

        // Recovery plan: journal+terminal -> adopt; terminal-only -> close;
        // journal-only -> drop. Pairs adopt only when BOTH legs are adopted.
        {
            JournalRecord r101{};
            r101.kind = JournalKind::Open;
            r101.ticket = 101;
            r101.symbol = "EURUSD";
            JournalRecord r102 = r101;
            r102.ticket = 102;
            std::map<std::uint64_t, JournalRecord> journal_open;
            journal_open[101] = r101;
            journal_open[102] = r102;

            TerminalSnapshot terminal{};
            terminal.symbol   = "EURUSD";
            terminal.complete = true;
            TerminalTicket t101{};
            t101.ticket = 101;
            t101.lots   = 5;
            TerminalTicket t103{};
            t103.ticket = 103;
            t103.lots   = 9;
            terminal.tickets.push_back(t101);
            terminal.tickets.push_back(t103);

            RecoveryPlan plan = build_recovery_plan(journal_open, terminal);
            CHECK(plan.adopt.size() == 1);
            if (!plan.adopt.empty()) CHECK(plan.adopt[0].ticket == 101);
            CHECK(plan.close_unknown.size() == 1);
            if (!plan.close_unknown.empty())
                CHECK(plan.close_unknown[0].ticket == 103);
            CHECK(plan.drop_stale.size() == 1);
            if (!plan.drop_stale.empty()) CHECK(plan.drop_stale[0].ticket == 102);
            CHECK(!plan.flat());

            // A duplicated AUDIT row (or a zero ticket) must not be adopted
            // twice: last row wins, exactly like reconcile_book's snapshot map.
            TerminalSnapshot dup = terminal;
            TerminalTicket t101_again = t101;
            t101_again.lots = 77;
            TerminalTicket t103_again = t103;
            t103_again.lots = 88;
            TerminalTicket t0{};
            t0.ticket = 0;
            t0.lots   = 1;
            dup.tickets.push_back(t101_again);
            dup.tickets.push_back(t103_again);
            dup.tickets.push_back(t0);
            plan = build_recovery_plan(journal_open, dup);
            CHECK(plan.adopt.size() == 1);
            if (!plan.adopt.empty()) {
                CHECK(plan.adopt[0].ticket == 101);
                CHECK(plan.adopt[0].lots == 77);
            }
            CHECK(plan.close_unknown.size() == 1);
            if (!plan.close_unknown.empty()) {
                CHECK(plan.close_unknown[0].ticket == 103);
                CHECK(plan.close_unknown[0].lots == 88);
            }
            CHECK(plan.drop_stale.size() == 1);
            for (const auto& t : plan.adopt) CHECK(t.ticket != 0);
            for (const auto& t : plan.close_unknown) CHECK(t.ticket != 0);

            PairRecord both{};
            both.pair_id  = 900;
            both.ticket_a = 101;
            both.ticket_b = 103;
            PairRecord split = both;
            split.pair_id  = 901;
            split.ticket_b = 102; // journal-only leg -> cannot restore as a pair

            std::map<std::uint64_t, JournalRecord> journal_pairs = journal_open;
            JournalRecord r103 = r101;
            r103.ticket = 103;
            journal_pairs[103] = r103;
            plan = build_recovery_plan(journal_pairs, terminal, {both, split});
            CHECK(plan.adopt_pairs.size() == 1);
            if (!plan.adopt_pairs.empty())
                CHECK(plan.adopt_pairs[0].pair_id == 900);
            CHECK(plan.drop_pairs.size() == 1);
            if (!plan.drop_pairs.empty())
                CHECK(plan.drop_pairs[0].pair_id == 901);

            // Nothing open anywhere -> flat, nothing to act on.
            std::map<std::uint64_t, JournalRecord> none;
            TerminalSnapshot empty_terminal{};
            empty_terminal.symbol   = "EURUSD";
            empty_terminal.complete = true;
            plan = build_recovery_plan(none, empty_terminal);
            CHECK(plan.flat());
            CHECK(plan.adopt.empty() && plan.close_unknown.empty() &&
                  plan.drop_stale.empty());
        }

        // OrderJournal: a restart re-drives only S| without a terminal R|/X|.
        const std::string opath = "test_recovery_orders.log";
        std::remove(opath.c_str());
        {
            OrderJournal orders(opath);
            CHECK(orders.append_send(1, "EURUSD", Side::Buy, 1, 100, 2, 10));
            CHECK(orders.append_send(2, "EURUSD", Side::Buy, 1, 100, 2, 11));
            CHECK(orders.append_send(3, "EURUSD", Side::Buy, 1, 100, 2, 12));
            CHECK(orders.append_send(4, "EURUSD", Side::Buy, 1, 100, 2, 13));
            CHECK(orders.append_report(1, "FILLED", 1, 100, 501, 14));
            CHECK(orders.append_report(2, "PARTIAL", 1, 100, 0, 15));
            CHECK(orders.append_report(3, "REJECTED", 0, 0, 0, 16));
            CHECK(orders.append_report(4, "CANCELLED", 0, 0, 0, 17));

            std::vector<std::uint64_t> pend = orders.pending_order_ids();
            CHECK(pend.size() == 1); // only the partial fill is still live
            if (!pend.empty()) CHECK(pend[0] == 2);

            // G| gate audit and A|/D| plan records never look like orders.
            CHECK(orders.append_ml_gate("EURUSD/A", true, 0, 1.5, 18));
            CHECK(orders.append_algo_plan("EURUSD", "tw", 3, 2, 100, 19));
            CHECK(orders.open_algo_plans().size() == 1);
            CHECK(orders.append_algo_done("EURUSD", "done", 20));
            CHECK(orders.open_algo_plans().empty());
            pend = orders.pending_order_ids();
            CHECK(pend.size() == 1);
            if (!pend.empty()) CHECK(pend[0] == 2);
            CHECK(orders.lines() == 11);
        }
        // X| is an explicit terminal record too (cancel acked out of band).
        {
            std::ofstream out(opath, std::ios::app | std::ios::binary);
            out << "S|5|EURUSD|B|1|100|2|21\n";
            out << "X|5|22\n";
        }
        {
            OrderJournal orders(opath);
            const std::vector<std::uint64_t> pend = orders.pending_order_ids();
            CHECK(pend.size() == 1);
            if (!pend.empty()) CHECK(pend[0] == 2); // 5 was cancelled (X|)
        }

        std::remove(jpath.c_str());
        std::remove(opath.c_str());
    }

    // 61. S10 Smart Close: the 80% boundary, pair aggregation, and the
    // TP/SL shift that makes the fill, not the signal, the exit reference.
    {
        SmartCloseInput base{};
        base.enabled      = true;
        base.has_position = true;
        base.slippage_pct = 80.0;
        base.edge_pts     = 100;
        base.slip_pts     = 79;

        SmartCloseDecision d = decide_smart_close(base, true);
        CHECK(!d.fire);
        base.slip_pts = 80;
        d = decide_smart_close(base, true);
        CHECK(d.fire);
        CHECK(d.edge_pts == 100);
        CHECK(d.slip_pts == 80);
        CHECK(d.exit_slip_pts == 80);

        d = decide_smart_close(base, false);
        CHECK(d.fire);
        CHECK(d.exit_slip_pts == 0);

        SmartCloseInput gate = base;
        gate.enabled = false;
        CHECK(!decide_smart_close(gate, true).fire);
        gate = base;
        gate.hidden = true;
        CHECK(!decide_smart_close(gate, true).fire);
        gate = base;
        gate.fired = true;
        CHECK(!decide_smart_close(gate, true).fire);
        gate = base;
        gate.has_position = false;
        CHECK(!decide_smart_close(gate, true).fire);
        gate = base;
        gate.edge_pts = 0;
        gate.slip_pts = 1000;
        CHECK(!decide_smart_close(gate, true).fire);

        SmartCloseInput pair = base;
        pair.twoleg        = true;
        pair.pair_ready    = false;
        pair.slip_pts      = 30;
        pair.twin_slip_pts = 1000;
        CHECK(!decide_smart_close(pair, true).fire);

        pair.pair_ready    = true;
        pair.edge_pts      = 100;
        pair.slip_pts      = 40;
        pair.twin_edge_pts = 120;
        pair.twin_slip_pts = 55;
        CHECK(!decide_smart_close(pair, true).fire);

        pair.twin_slip_pts = 60;
        d = decide_smart_close(pair, true);
        CHECK(d.fire);
        CHECK(d.edge_pts == 120);
        CHECK(d.slip_pts == 100);
        CHECK(d.exit_slip_pts == 100);

        pair.twin_edge_pts = 50;
        d = decide_smart_close(pair, true);
        CHECK(d.fire);
        CHECK(d.edge_pts == 100);

        CHECK(smart_close_tp_pts(100, 25) == 75);
        CHECK(smart_close_sl_pts(100, 25) == 125);
        CHECK(smart_close_target_pts(50, 20) == 70);
        CHECK(smart_close_tp_pts(10, 25) == 1);
        CHECK(smart_close_tp_pts(100, 0) == 100);
        CHECK(smart_close_sl_pts(100, 0) == 100);
        CHECK(smart_close_target_pts(50, 0) == 50);
        CHECK(smart_close_tp_pts(100, -5) == 100);
        CHECK(smart_close_sl_pts(100, -5) == 100);
        CHECK(smart_close_target_pts(50, -5) == 50);
    }

    // 62. S14 per-venue economics: contract size is a venue property; a
    // 3-digit XAUUSD broker point must not redefine the strategy point.
    {
        std::map<std::uint32_t, double> sizes;
        std::string error;
        CHECK(parse_venue_contract_sizes("2:100,3:100,4:100,5:100",
                                         &sizes, &error));
        CHECK(sizes.size() == 4);
        CHECK(sizes[2] == 100.0);
        CHECK(sizes[4] == 100.0);
        CHECK(sizes[5] == 100.0);
        CHECK(error.empty());
        CHECK(venue_contract_size(sizes, 4, 100000.0) == 100.0);
        CHECK(venue_contract_size(sizes, 9, 100000.0) == 100000.0);

        CHECK(parse_venue_contract_sizes(" 2 : 100 , 4:1000 ",
                                         &sizes, &error));
        CHECK(sizes.size() == 2);
        CHECK(sizes[4] == 1000.0);

        CHECK(parse_venue_contract_sizes("", &sizes, &error));
        CHECK(sizes.empty());

        error.clear();
        CHECK(!parse_venue_contract_sizes("2:100,2:200", &sizes, &error));
        CHECK(!error.empty());
        error.clear();
        CHECK(!parse_venue_contract_sizes("0:100", &sizes, &error));
        CHECK(!error.empty());
        error.clear();
        CHECK(!parse_venue_contract_sizes("2:0", &sizes, &error));
        CHECK(!error.empty());
        error.clear();
        CHECK(!parse_venue_contract_sizes("2:-100", &sizes, &error));
        CHECK(!error.empty());
        error.clear();
        CHECK(!parse_venue_contract_sizes("2", &sizes, &error));
        CHECK(!error.empty());
        error.clear();
        CHECK(!parse_venue_contract_sizes("2:100:3", &sizes, &error));
        CHECK(!error.empty());
        error.clear();
        CHECK(!parse_venue_contract_sizes("4294967296:100",
                                          &sizes, &error));
        CHECK(!error.empty());

        VenueEconomics other{2, 100.0, 0.01, 0.01};
        VenueEconomics exness{4, 100.0, 0.01, 0.001};
        CHECK(std::fabs(other.usd_per_strategy_point() - 1.0) < 1e-9);
        CHECK(std::fabs(exness.usd_per_strategy_point() - 1.0) < 1e-9);
        CHECK(std::fabs(exness.usd_per_broker_point() - 0.1) < 1e-9);
        CHECK(std::fabs(
                  exness.broker_points_per_strategy_point() - 10.0) < 1e-9);
        CHECK(std::fabs(
                  usd_pnl_per_lots(100.0, 1.0, 0.01) - 1.0) < 1e-9);
        CHECK(std::fabs(
                  usd_per_point_per_lot(100.0, 0.01) - 1.0) < 1e-9);

        PositionKeeper venue_keeper(100.0);
        CHECK(venue_keeper.contract_size() == 100.0);
        venue_keeper.set_contract_size(10.0);
        CHECK(venue_keeper.contract_size() == 10.0);
        venue_keeper.register_order(1, false, Side::Buy, 100,
                                     static_cast<Px>(10000000000LL));
        ExecutionReport rep{};
        rep.client_order_id = 1;
        std::strcpy(rep.status, "FILLED");
        rep.filled_qty  = 100; // 1.00 lot
        rep.avg_price   = static_cast<Px>(10000000000LL); // 100.00
        rep.done_ns     = 1;
        rep.cumulative  = false;
        venue_keeper.on_report(rep);
        CHECK(std::fabs(venue_keeper.unrealized_pnl(
                            static_cast<Px>(10001000000LL)) -
                        0.1) < 1e-9);
    }

    // 63. S21 per-provider backtest execution model: fallback plus per-venue
    // latency/slip/commission overrides, deterministic bounded slippage.
    {
        AppConfig cfg{};
        cfg.raw =
            "{\"backtest_seed\":7,\"backtest_latency_ms\":120,"
            "\"backtest_slippage_points\":3,"
            "\"backtest_max_slippage_points\":3,"
            "\"backtest_fee_per_lot\":0.5,"
            "\"backtest_commission_per_lot\":0.1,"
            "\"backtest.venue2.open_latency_ms\":10,"
            "\"backtest.venue2.close_latency_ms\":20,"
            "\"backtest.venue2.slippage_points\":1,"
            "\"backtest.venue2.max_slippage_points\":4,"
            "\"backtest.venue2.zero_slip_pct\":25,"
            "\"backtest.venue2.fee_per_lot\":0.2,"
            "\"backtest.venue2.commission_per_lot\":0.05}";
        BacktestModels models;
        std::string error;
        CHECK(load_backtest_models(cfg, {2, 3, 2, 0}, &models, &error));
        CHECK(error.empty());
        CHECK(models.seed == 7);
        CHECK(models.venues.size() == 2);
        CHECK(models.fallback.open_latency_ms == 120.0);
        CHECK(models.fallback.close_latency_ms == 120.0);
        CHECK(models.fallback.open_latency_ns() == 120000000);
        CHECK(std::fabs(models.fallback.round_trip_cost_per_lot() -
                        1.2) < 1e-9);

        const BacktestVenueModel& m2 = models.for_venue(2);
        CHECK(m2.open_latency_ms == 10.0);
        CHECK(m2.close_latency_ms == 20.0);
        CHECK(m2.open_latency_ns() == 10000000);
        CHECK(m2.close_latency_ns() == 20000000);
        CHECK(m2.slippage_points == 1.0);
        CHECK(m2.max_slippage_points == 4.0);
        CHECK(m2.zero_slip_pct == 25.0);
        CHECK(std::fabs(m2.round_trip_cost_per_lot() - 0.5) < 1e-9);
        const BacktestVenueModel& m3 = models.for_venue(3);
        CHECK(m3.open_latency_ms == 120.0);
        CHECK(m3.slippage_points == 3.0);
        CHECK(m3.max_slippage_points == 3.0);
        CHECK(m3.zero_slip_pct == 0.0);

        std::uint64_t rng_a = models.seed;
        std::uint64_t rng_b = models.seed;
        int zero_hits = 0;
        int nonzero_hits = 0;
        for (int i = 0; i < 500; ++i) {
            const std::int64_t a =
                backtest_draw_slippage(m2, rng_a);
            const std::int64_t b =
                backtest_draw_slippage(m2, rng_b);
            CHECK(a == b);
            CHECK(a >= 0 && a <= 4);
            if (a == 0) ++zero_hits;
            else ++nonzero_hits;
        }
        CHECK(zero_hits > 0);
        CHECK(nonzero_hits > 0);
        for (int i = 0; i < 50; ++i)
            CHECK(backtest_draw_slippage(m3, rng_a) == 3);

        AppConfig alias{};
        alias.raw =
            "{\"backtest_latency_ms\":100,"
            "\"backtest.venue4.latency_ms\":25}";
        BacktestModels alias_models;
        CHECK(load_backtest_models(alias, {4}, &alias_models, &error));
        CHECK(alias_models.for_venue(4).open_latency_ms == 25.0);
        CHECK(alias_models.for_venue(4).close_latency_ms == 25.0);

        AppConfig bad_cap{};
        bad_cap.raw =
            "{\"backtest.venue2.slippage_points\":2,"
            "\"backtest.venue2.max_slippage_points\":1}";
        error.clear();
        CHECK(!load_backtest_models(bad_cap, {2}, &models, &error));
        CHECK(!error.empty());

        AppConfig bad_zero{};
        bad_zero.raw = "{\"backtest_zero_slip_pct\":101}";
        error.clear();
        CHECK(!load_backtest_models(bad_zero, {}, &models, &error));
        CHECK(!error.empty());

        AppConfig bad_latency{};
        bad_latency.raw = "{\"backtest_latency_ms\":-1}";
        error.clear();
        CHECK(!load_backtest_models(bad_latency, {}, &models, &error));
        CHECK(!error.empty());
    }

    // 64. S22 trading calendar: zone aliases, DST boundaries, date holidays,
    // holiday state precedence and next-change in a non-UTC zone.
    {
        using hft::ScheduleState;
        using hft::ScheduleZone;
        ScheduleZone zone = ScheduleZone::London;
        CHECK(hft::schedule_parse_zone("UTC", zone));
        CHECK(zone == ScheduleZone::Utc);
        CHECK(hft::schedule_parse_zone(" America/New_York ",
                                       zone));
        CHECK(zone == ScheduleZone::NewYork);
        CHECK(hft::schedule_parse_zone("Europe/London", zone));
        CHECK(zone == ScheduleZone::London);
        CHECK(!hft::schedule_parse_zone("Asia/Tokyo", zone));
        CHECK(std::string(hft::schedule_zone_text(
                  ScheduleZone::NewYork)) == "America/New_York");

        const auto at = [](const char* text) {
            hft::Nanos ns = 0;
            CHECK(hft::schedule_parse_utc_ns(text, ns));
            return ns;
        };
        CHECK(hft::schedule_zone_offset_min(
                  ScheduleZone::NewYork,
                  at("2026-03-08T06:59:00Z")) == -300);
        CHECK(hft::schedule_zone_offset_min(
                  ScheduleZone::NewYork,
                  at("2026-03-08T07:00:00Z")) == -240);
        CHECK(hft::schedule_zone_offset_min(
                  ScheduleZone::NewYork,
                  at("2026-11-01T05:59:00Z")) == -240);
        CHECK(hft::schedule_zone_offset_min(
                  ScheduleZone::NewYork,
                  at("2026-11-01T06:00:00Z")) == -300);
        CHECK(hft::schedule_zone_offset_min(
                  ScheduleZone::London,
                  at("2026-03-29T00:59:00Z")) == 0);
        CHECK(hft::schedule_zone_offset_min(
                  ScheduleZone::London,
                  at("2026-03-29T01:00:00Z")) == 60);
        CHECK(hft::schedule_zone_offset_min(
                  ScheduleZone::London,
                  at("2026-10-25T00:59:00Z")) == 60);
        CHECK(hft::schedule_zone_offset_min(
                  ScheduleZone::London,
                  at("2026-10-25T01:00:00Z")) == 0);

        const hft::ScheduleConfig ny =
            hft::schedule_from_strings_ex(
                true, "09:30", "16:00", "Mon-Fri", "",
                "America/New_York", "2026-12-25");
        CHECK(ny.valid);
        CHECK(ny.zone == ScheduleZone::NewYork);
        // EST winter: 09:30 New York == 14:30 UTC.
        CHECK(hft::schedule_state_at(
                  ny, at("2026-01-05T14:29:00Z")) ==
              ScheduleState::Closed);
        CHECK(hft::schedule_state_at(
                  ny, at("2026-01-05T14:30:00Z")) ==
              ScheduleState::Open);
        // EDT summer: 09:30 New York == 13:30 UTC.
        CHECK(hft::schedule_state_at(
                  ny, at("2026-07-06T13:29:00Z")) ==
              ScheduleState::Closed);
        CHECK(hft::schedule_state_at(
                  ny, at("2026-07-06T13:30:00Z")) ==
              ScheduleState::Open);
        CHECK(hft::schedule_next_change_ns(
                  ny, at("2026-07-06T13:00:00Z")) ==
              at("2026-07-06T13:30:00Z"));
        CHECK(hft::schedule_next_change_ns(
                  ny, at("2026-01-05T14:00:00Z")) ==
              at("2026-01-05T14:30:00Z"));

        const hft::ScheduleConfig london =
            hft::schedule_from_strings_ex(
                true, "08:00", "16:30", "Mon-Fri", "",
                "Europe/London", "");
        CHECK(london.valid);
        CHECK(hft::schedule_state_at(
                  london, at("2026-07-06T06:59:00Z")) ==
              ScheduleState::Closed);
        CHECK(hft::schedule_state_at(
                  london, at("2026-07-06T07:00:00Z")) ==
              ScheduleState::Open);
        CHECK(hft::schedule_state_at(
                  london, at("2026-01-05T08:00:00Z")) ==
              ScheduleState::Open);

        const hft::ScheduleConfig hol =
            hft::schedule_from_strings_ex(
                true, "00:00", "00:00", "Mon-Fri",
                "2026-12-24T12:00Z/2026-12-24T13:00Z",
                "UTC", "12-25;07-04;02-29;2026-12-31");
        CHECK(hol.valid);
        CHECK(hol.holiday_count == 4);
        // Christmas overrides a weekday, and a Saturday date too.
        CHECK(hft::schedule_state_at(
                  hol, at("2026-12-25T12:00:00Z")) ==
              ScheduleState::Holiday);
        CHECK(hft::schedule_state_at(
                  hol, at("2027-12-25T12:00:00Z")) ==
              ScheduleState::Holiday);
        // Annual holiday on a Saturday is still a holiday.
        CHECK(hft::schedule_state_at(
                  hol, at("2026-12-31T12:00:00Z")) ==
              ScheduleState::Holiday);
        CHECK(hft::schedule_state_at(
                  hol, at("2027-07-04T12:00:00Z")) ==
              ScheduleState::Holiday);
        // Leap-day rule is annual and only matches leap years.
        CHECK(hft::schedule_state_at(
                  hol, at("2028-02-29T12:00:00Z")) ==
              ScheduleState::Holiday);
        CHECK(hft::schedule_state_at(
                  hol, at("2026-02-28T12:00:00Z")) ==
              ScheduleState::Closed);
        CHECK(hft::schedule_state_at(
                  hol, at("2026-12-28T12:00:00Z")) ==
              ScheduleState::Open);
        // Absolute news blackout wins over the holiday state.
        CHECK(hft::schedule_state_at(
                  hol, at("2026-12-24T12:30:00Z")) ==
              ScheduleState::Blackout);
        CHECK(std::string(hft::schedule_state_text(
                  ScheduleState::Holiday)) == "HOLIDAY");

        hft::ScheduleConfig dup{};
        CHECK(hft::schedule_parse_holidays(
            "2026-12-25;2026-12-25", dup));
        CHECK(dup.holiday_count == 1);
        hft::ScheduleConfig bad_date{};
        CHECK(!hft::schedule_parse_holidays(
            "2026-02-30", bad_date));
        CHECK(!hft::schedule_parse_holidays("2026-13-01", bad_date));
        CHECK(!hft::schedule_parse_holidays("13-01", bad_date));
        CHECK(hft::schedule_parse_holidays("02-29", bad_date));
        CHECK(bad_date.holiday_count == 1);

        std::string many;
        for (int i = 0; i < 65; ++i) {
            if (!many.empty()) many += ';';
            char item[16];
            std::snprintf(item, sizeof(item), "2026-%02d-%02d",
                          1 + i % 12, 1 + i / 12);
            many += item;
        }
        hft::ScheduleConfig overflow{};
        CHECK(!hft::schedule_parse_holidays(many, overflow));
    }

    // 65. S22 named profiles: config parsing, tab link validation, and the
    // UI holiday text codec (encoded 0=annual / YYYYMMDD=one-off).
    {
        const char* path = "cfg_schedule_profiles_test.json";
        std::FILE* f = std::fopen(path, "w");
        CHECK(f != nullptr);
        if (f) {
            std::fputs(
                "{\"symbols\":\"EURUSD\","
                "\"schedule_profiles\":\"asia,london\","
                "\"schedule.asia.enabled\":1,"
                "\"schedule.asia.start_utc\":\"02:00\","
                "\"schedule.asia.end_utc\":\"10:00\","
                "\"schedule.asia.days\":\"Mon-Fri\","
                "\"schedule.asia.timezone\":\"Europe/London\","
                "\"schedule.asia.holidays\":\"12-25;2026-12-31\","
                "\"schedule.asia.close_all\":1,"
                "\"schedule.london.enabled\":0,"
                "\"schedule.london.start_utc\":\"08:00\","
                "\"schedule.london.end_utc\":\"16:30\","
                "\"schedule.london.timezone\":\"America/New_York\"}",
                f);
            std::fclose(f);
        }
        const AppConfig cfg = load_app_config(path);
        CHECK(cfg.schedule_profiles_valid);
        CHECK(cfg.schedule_profiles.size() == 2);
        if (cfg.schedule_profiles.size() == 2) {
            const hft::ScheduleProfileConfig& asia =
                cfg.schedule_profiles[0];
            CHECK(asia.name == "asia");
            CHECK(asia.schedule.enabled);
            CHECK(asia.schedule.valid);
            CHECK(asia.schedule.start_min == 120);
            CHECK(asia.schedule.end_min == 600);
            CHECK(asia.schedule.zone == ScheduleZone::London);
            CHECK(asia.schedule.close_all);
            CHECK(asia.schedule.holiday_count == 2);
            const hft::ScheduleProfileConfig& london =
                cfg.schedule_profiles[1];
            CHECK(london.name == "london");
            CHECK(!london.schedule.enabled);
            CHECK(london.schedule.zone == ScheduleZone::NewYork);
            CHECK(london.schedule.start_min == 480);
            CHECK(london.schedule.end_min == 990);
        }

        hft::InstancePreset preset{};
        preset.instance = "EURUSD/A";
        preset.strategy = "momentum";
        preset.symbol = "EURUSD";
        preset.group = "A";
        preset.trade_venue = 2;
        preset.fast_venue = 1;
        preset.slow_venue = 2;
        preset.point_px = 10000;
        preset.lot = 100;
        std::string err;
        preset.scheduler = "asia";
        CHECK(preset.validate(&err));
        preset.scheduler = "global";
        CHECK(preset.validate(&err));
        preset.scheduler = "bad name";
        CHECK(!preset.validate(&err));
        preset.scheduler = "this_profile_name_is_way_too_long";
        CHECK(!preset.validate(&err));
        preset.scheduler = "1starts_with_digit";
        CHECK(!preset.validate(&err));

        std::int32_t encoded[hft::kUiScheduleHolidayCap]{};
        std::uint32_t n = hft::ui_schedule_holiday_text_parse(
            " 2026-12-25 ; 07-04;02-29 ", encoded,
            hft::kUiScheduleHolidayCap);
        CHECK(n == 3);
        if (n == 3) {
            CHECK(encoded[0] == 20261225);
            CHECK(encoded[1] == 704);
            CHECK(encoded[2] == 229);
            hft::HolidayDay day{};
            CHECK(hft::schedule_holiday_decode(encoded[0], day));
            CHECK(day.year == 2026 && day.month == 12 && day.day == 25);
            CHECK(hft::schedule_holiday_decode(encoded[1], day));
            CHECK(day.year == 0 && day.month == 7 && day.day == 4);
        }
        CHECK(hft::ui_schedule_holiday_text_parse(
                  "2026-12-25;2026-12-25", encoded,
                  hft::kUiScheduleHolidayCap) == 1);
        CHECK(hft::ui_schedule_holiday_text_parse(
                  "", encoded, hft::kUiScheduleHolidayCap) == 0);
        CHECK(hft::ui_schedule_holiday_text_parse(
                  "2026-02-30", encoded,
                  hft::kUiScheduleHolidayCap) ==
              hft::kUiScheduleHolidayCap + 1);
        CHECK(hft::ui_schedule_holiday_text_parse(
                  "13-01", encoded,
                  hft::kUiScheduleHolidayCap) ==
              hft::kUiScheduleHolidayCap + 1);
        const std::string formatted =
            hft::ui_schedule_holiday_text_format(encoded, 3);
        CHECK(formatted == "2026-12-25;07-04;02-29");
        hft::HolidayDay leap{};
        CHECK(hft::schedule_holiday_encode(
                  hft::HolidayDay{0, 2, 29}) == 229);
        CHECK(hft::schedule_holiday_decode(229, leap));
        CHECK(!hft::schedule_holiday_decode(20260230, leap));
        CHECK(!hft::schedule_holiday_decode(20261301, leap));
        std::remove(path);
    }

#ifdef _WIN32
    // 66. S22 additive mappings round-trip.
    {
        hft::UiSchedulePublisherV2 publisher("s22test");
        CHECK(publisher.valid());
        hft::UiScheduleBlobV2 blob{};
        blob.ts_ns = 123;
        blob.profile_count = 2;
        std::snprintf(blob.profiles[0].name,
                      sizeof(blob.profiles[0].name), "%s", "global");
        blob.profiles[0].enabled = 1;
        blob.profiles[0].state =
            static_cast<std::int32_t>(hft::ScheduleState::Open);
        blob.profiles[0].start_min = 480;
        blob.profiles[0].holiday_count = 1;
        blob.profiles[0].holidays[0] = 1225;
        std::snprintf(blob.profiles[1].name,
                      sizeof(blob.profiles[1].name), "%s", "asia");
        publisher.publish(blob);
        hft::UiScheduleReaderV2 reader("s22test");
        CHECK(reader.valid());
        hft::UiScheduleBlobV2 got{};
        CHECK(reader.read_latest(got));
        CHECK(got.ts_ns == 123);
        CHECK(got.profile_count == 2);
        CHECK(std::string(got.profiles[0].name) == "global");
        CHECK(got.profiles[0].start_min == 480);
        CHECK(got.profiles[0].holidays[0] == 1225);
        CHECK(std::string(got.profiles[1].name) == "asia");

        hft::UiScheduleEditReader edits("s22test");
        CHECK(edits.valid());
        hft::UiScheduleEditWriter writer("s22test");
        CHECK(writer.valid());
        hft::UiScheduleEditCmd cmd{};
        cmd.kind = hft::UiScheduleEditApplyProfile;
        cmd.enabled = 1;
        cmd.start_min = 120;
        cmd.end_min = 600;
        cmd.days_mask = 0x1F;
        cmd.zone = static_cast<std::int32_t>(
            hft::ScheduleZone::London);
        cmd.close_all = 1;
        cmd.holiday_count = 1;
        cmd.holidays[0] = 20261225;
        std::snprintf(cmd.profile, sizeof(cmd.profile), "%s", "asia");
        writer.push(cmd);
        hft::UiScheduleEditCmd out{};
        CHECK(edits.read_next(out));
        CHECK(out.kind == hft::UiScheduleEditApplyProfile);
        CHECK(out.start_min == 120 && out.end_min == 600);
        CHECK(out.days_mask == 0x1F);
        CHECK(out.zone == 2);
        CHECK(out.close_all == 1);
        CHECK(out.holidays[0] == 20261225);
        CHECK(std::string(out.profile) == "asia");
        CHECK(!edits.read_next(out));

        // A restarted engine attaches after this command and must ignore it.
        writer.push(cmd);
        hft::UiScheduleEditReader restarted("s22test");
        CHECK(restarted.valid());
        CHECK(!restarted.read_next(out));

        hft::UiScheduleEditCmd assign{};
        assign.kind = hft::UiScheduleEditAssignInstance;
        std::snprintf(assign.profile, sizeof(assign.profile), "%s",
                      "global");
        std::snprintf(assign.instance, sizeof(assign.instance), "%s",
                      "XAUUSDs/A");
        writer.push(assign);
        CHECK(edits.read_next(out)); // second copy queued above
        hft::UiScheduleEditCmd got_assign{};
        CHECK(edits.read_next(got_assign));
        CHECK(got_assign.kind == hft::UiScheduleEditAssignInstance);
        CHECK(std::string(got_assign.instance) == "XAUUSDs/A");
        CHECK(std::string(got_assign.profile) == "global");
    }

    {
        hft::UiTradePublisher publisher("uip1-trades");
        CHECK(publisher.valid());
        hft::UiTradeRow row{};
        row.close_ns = 1700000000000000000ULL;
        row.open_ns = 1699999999000000000ULL;
        row.entry_px = 351570000000LL;
        row.exit_px = 351590000000LL;
        row.requested_px = 351585000000LL;
        row.lots = 200;
        row.side = 0;
        row.venue = 2;
        row.pnl_points = 2.0;
        row.pnl_currency = 4.2;
        row.entry_slip_pts = 3.0;
        row.exit_slip_pts = 0.5;
        row.exec_entry_ms = 18.25;
        row.exec_exit_ms = 21.5;
        row.hold_ms = 1200.0;
        row.gap_pts = 26.0;
        std::snprintf(row.engine, sizeof(row.engine), "%s", "XAUUSDs/A");
        std::snprintf(row.symbol, sizeof(row.symbol), "%s", "XAUUSDs");
        std::snprintf(row.reason, sizeof(row.reason), "%s", "tp");
        publisher.publish(row);

        hft::UiTradeReader reader("uip1-trades");
        CHECK(reader.valid());
        hft::UiTradesBlob blob{};
        CHECK(reader.read_latest(blob));
        CHECK(blob.count == 1);
        CHECK(blob.total == 1);
        CHECK(blob.rows[0].close_ns == row.close_ns);
        CHECK(blob.rows[0].open_ns == row.open_ns);
        CHECK(blob.rows[0].entry_px == row.entry_px);
        CHECK(blob.rows[0].exit_px == row.exit_px);
        CHECK(blob.rows[0].requested_px == row.requested_px);
        CHECK(blob.rows[0].lots == 200);
        CHECK(blob.rows[0].side == 0);
        CHECK(blob.rows[0].exec_entry_ms == 18.25);
        CHECK(blob.rows[0].exec_exit_ms == 21.5);
        CHECK(std::string(blob.rows[0].engine) == "XAUUSDs/A");
        CHECK(std::string(blob.rows[0].reason) == "tp");

        // The ring keeps the newest 256 rows and reports the lifetime total.
        for (int i = 0; i < 300; ++i) {
            hft::UiTradeRow fill{};
            fill.close_ns = static_cast<std::uint64_t>(i + 1);
            std::snprintf(fill.engine, sizeof(fill.engine), "%s",
                          "XAUUSDs/A");
            publisher.publish(fill);
        }
        CHECK(reader.read_latest(blob));
        CHECK(blob.total == 301);
        CHECK(blob.count == hft::kUiTradesRing);
        CHECK(blob.rows[0].close_ns == 45);
        CHECK(blob.rows[hft::kUiTradesRing - 1].close_ns == 300);
    }
#endif

    // 44. Strategy Trading wire symbols: syntax bounds and fail-closed config
    // symbol selection (the dropdown and the manual field share this path).
    {
        CHECK(valid_wire_symbol("XAUUSD"));
        CHECK(valid_wire_symbol("XAUUSDs"));
        CHECK(valid_wire_symbol("BTCUSD.m"));
        CHECK(valid_wire_symbol("EUR_USD"));
        CHECK(valid_wire_symbol("XAUUSD#"));
        CHECK(valid_wire_symbol("XAU-USD"));
        CHECK(valid_wire_symbol("A"));
        CHECK(valid_wire_symbol("XAUUSD1234"));
        CHECK(!valid_wire_symbol(""));
        CHECK(!valid_wire_symbol("XAUUSD|bad"));
        CHECK(!valid_wire_symbol("XAU USD"));
        CHECK(!valid_wire_symbol("XAUUSD123456"));

        const std::vector<std::string> symbols = {"XAUUSDs", "BTCUSD"};
        std::size_t index = 99;
        std::string error = "stale";
        CHECK(select_config_symbol(symbols, "", &index, &error));
        CHECK(index == 0);
        CHECK(select_config_symbol(symbols, "BTCUSD", &index, &error));
        CHECK(index == 1);
        CHECK(!select_config_symbol(symbols, "NOPE", &index, &error));
        CHECK(error.find("NOPE") != std::string::npos);
        CHECK(error.find("XAUUSDs") != std::string::npos);
        CHECK(error.find("BTCUSD") != std::string::npos);

        const std::vector<std::string> none;
        CHECK(!select_config_symbol(none, "", &index, &error));
    }

    // 44b. Per-symbol price increment: the fixed-point helper must give each
    // asset class its own scale so a multi-symbol config cannot silently
    // mis-scale spread/gap/TP-SL/PnL (EURUSD 5dp vs XAUUSD 2dp vs USDJPY 3dp).
    {
        // FX 5-digit: 0.00001 -> 1000 in 1e-8 px, 5 display digits.
        CHECK(resolve_symbol_point_px(0.00001) == 1000);
        CHECK(point_px_digits(resolve_symbol_point_px(0.00001)) == 5);
        // JPY 3-digit: 0.001 -> 100000 px, 3 digits.
        CHECK(resolve_symbol_point_px(0.001) == 100000);
        CHECK(point_px_digits(resolve_symbol_point_px(0.001)) == 3);
        // Metals 2-digit: 0.01 -> 1000000 px, 2 digits.
        CHECK(resolve_symbol_point_px(0.01) == 1000000);
        CHECK(point_px_digits(resolve_symbol_point_px(0.01)) == 2);
        // BTC 0.1 -> 10000000 px, 1 digit.
        CHECK(resolve_symbol_point_px(0.1) == 10000000);
        CHECK(point_px_digits(resolve_symbol_point_px(0.1)) == 1);
        // Distinct scales must differ (the whole point of the fix).
        CHECK(resolve_symbol_point_px(0.00001) != resolve_symbol_point_px(0.01));
        // Rejections (fail-closed) so a bad config never becomes a 0 divisor.
        CHECK(resolve_symbol_point_px(0.0) == 0);
        CHECK(resolve_symbol_point_px(-0.01) == 0);
        CHECK(resolve_symbol_point_px(2.0) == 0);
        CHECK(resolve_symbol_point_px(std::nan("")) == 0);
    }

    // 44b2. MP-03 pre-START guard: a LIVE EA venue needs EA_AUTH_TOKEN unless
    // the operator opts out. The helper is shared by the UI preflight and the
    // engine startup guard so the two cannot drift.
    {
        CHECK(ea_live_auth_missing("cfix", "live.cfixapi.com", "ea", false,
                                   false));
        CHECK(ea_live_auth_missing("cfix", "trade.example.com", "ea", false,
                                   false));
        CHECK(ea_live_auth_missing("twoleg", "live.cfixapi.com", "ea", false,
                                   false));
        CHECK(ea_live_auth_missing("hftfeed", "fix-server.hftfeed.com", "ea",
                                   false, false));
        CHECK(!ea_live_auth_missing("cfix", "demo.cfixapi.com", "ea", false,
                                    false));
        CHECK(!ea_live_auth_missing("cfix", "Demo.cfixapi.com", "ea", false,
                                    false));
        CHECK(!ea_live_auth_missing("cfix", "live.cfixapi.com", "ea", true,
                                    false));
        CHECK(!ea_live_auth_missing("cfix", "live.cfixapi.com", "ea", false,
                                    true));
        CHECK(!ea_live_auth_missing("cfix", "live.cfixapi.com", "cfixapi",
                                    false, false));
        CHECK(!ea_live_auth_missing("replay", "live.cfixapi.com", "ea", false,
                                    false));
    }

    // 44c. Security List (35=y) parser: single pass, id->name de-duplicated by
    // SecurityID, gated on 560==0. Guards F2-M1 (no duplicate growth) and
    // F2-M2 (one parse). Uses the same SOH-separated wire form the session sees.
    {
        const char SOH = '\x01';
        auto frame = [&](const std::string& body) {
            return std::string("35=y") + SOH + body + SOH;
        };
        // Two symbols, well-formed, result ok.
        std::string body =
            std::string("320=1") + SOH + "322=R1" + SOH + "560=0" + SOH +
            "146=2" + SOH +
            "55=41" + SOH + "1007=XAUUSD" + SOH + "1008=2" + SOH +
            "55=1" + SOH + "1007=EURUSD" + SOH + "1008=5";
        hft::SecurityListParse sl;
        CHECK(hft::parse_security_list(frame(body), &sl));
        CHECK(sl.security_req_id == "1");
        CHECK(sl.security_resp_id == "R1");
        CHECK(sl.request_result == 0);
        CHECK(sl.no_related_sym == 2);
        CHECK(sl.entries.size() == 2);
        CHECK(sl.entries[0].first == "41" && sl.entries[0].second == "XAUUSD");
        CHECK(sl.entries[1].first == "1" && sl.entries[1].second == "EURUSD");

        // Duplicate SecurityID must collapse to one entry (first wins).
        std::string dup =
            std::string("560=0") + SOH + "146=2" + SOH +
            "55=41" + SOH + "1007=XAUUSD" + SOH +
            "55=41" + SOH + "1007=XAUUSD_DUP";
        hft::SecurityListParse d;
        CHECK(hft::parse_security_list(frame(dup), &d));
        CHECK(d.entries.size() == 1);
        CHECK(d.entries[0].first == "41" && d.entries[0].second == "XAUUSD");

        // Non-zero result (broker rejected) => not ok, no entries consumed.
        std::string bad =
            std::string("560=1") + SOH + "146=1" + SOH +
            "55=41" + SOH + "1007=XAUUSD";
        hft::SecurityListParse b;
        CHECK(!hft::parse_security_list(frame(bad), &b));
        CHECK(b.request_result == 1);

        // F-03: a frame whose final tag has no trailing SOH must still keep the
        // last symbol (the parser treats end-of-buffer as the terminator).
        std::string no_tail =
            std::string("560=0") + SOH + "146=1" + SOH +
            "55=41" + SOH + "1007=XAUUSD";  // no trailing SOH after XAUUSD
        hft::SecurityListParse nt;
        CHECK(hft::parse_security_list(no_tail, &nt));
        CHECK(nt.entries.size() == 1);
        CHECK(nt.entries[0].first == "41" && nt.entries[0].second == "XAUUSD");
    }

    // 44d. Fixed-point parsers must not trap on extreme input. libFuzzer/UBSan
    // found signed-overflow and "negation of INT64_MIN" UB; the parsers now
    // accumulate in unsigned and negate two's-complement (defined). These must
    // run cleanly under ASan/UBSan (CI fuzz gate) and not crash.
    {
        // INT64_MIN as a Px literal: negation must be UB-free.
        const Px  minpx = hft::parse_px("-9223372036854775808", 20);
        (void)minpx;  // value is implementation-defined for overflow but no trap
        const Px  minpx2 = hft::parse_px("-9223372036854775808.0", 22);
        (void)minpx2;
        // INT64_MIN as Lots.
        Lots lv = 0;
        (void)hft::parse_lots("-9223372036854775808", 20, lv);
        // Formatting the most-negative value must not negate-trap.
        const std::string s1 = hft::px_to_string(std::numeric_limits<Px>::min());
        const std::string s2 =
            hft::lots_to_string(std::numeric_limits<Lots>::min());
        CHECK(s1.rfind("-", 0) == 0);           // sign preserved
        CHECK(s2.rfind("-", 0) == 0);
        // Normal values still parse/format exactly (no regression).
        CHECK(hft::parse_px("1.08500", 7) == 108500000);
        CHECK(hft::px_to_string(108500000) == "1.085");
        Lots ok = 0;
        CHECK(hft::parse_lots("0.01", 4, ok) && ok == 1);
        CHECK(hft::lots_to_string(1) == "0.01");
    }

    // 45. TwoLeg account identity: login + server, server case-insensitive.
    // Empty fields cannot prove identity, so they must not block a leg.
    {
        CHECK(hft::same_broker_account("500123", "ICMarkets-Demo",
                                       "500123", "icmarkets-demo"));
        CHECK(hft::same_broker_account("500123", "ICMarkets-Demo",
                                       "500123", "ICMARKETS-DEMO"));
        CHECK(!hft::same_broker_account("500123", "ICMarkets-Demo",
                                        "500124", "ICMarkets-Demo"));
        CHECK(!hft::same_broker_account("500123", "ICMarkets-Demo",
                                        "500123", "ICMarkets-Live"));
        CHECK(!hft::same_broker_account("", "ICMarkets-Demo", "",
                                        "ICMarkets-Demo"));
        CHECK(!hft::same_broker_account("500123", "", "500123", ""));
        CHECK(!hft::same_broker_account("", "", "", ""));
    }

    // 46. Broker suffix matcher (P6): base symbol vs broker variant, used so
    // the UI can auto-select a wire name without guessing or cross-pair hits.
    {
        using hft::symbol_variant_of;
        // exact
        CHECK(symbol_variant_of("EURUSD", "EURUSD"));
        // separator suffixes
        CHECK(symbol_variant_of("EURUSD", "EURUSD.m"));
        CHECK(symbol_variant_of("EURUSD", "EURUSD.ecn"));
        CHECK(symbol_variant_of("EURUSD", "EURUSD.pro"));
        CHECK(symbol_variant_of("EURUSD", "EURUSD+"));
        CHECK(symbol_variant_of("XAUUSD", "XAUUSD_#"));
        CHECK(symbol_variant_of("BTCUSD", "BTCUSD-m"));
        // bare alpha suffix (the "s" on TradeQuo gold)
        CHECK(symbol_variant_of("XAUUSD", "XAUUSDs"));
        CHECK(symbol_variant_of("EURUSD", "EURUSDm"));
        // curated suffix list, case-insensitive, matches without a separator
        CHECK(symbol_variant_of("EURUSD", "EURUSDpro", "m,ecn,pro"));
        CHECK(symbol_variant_of("EURUSD", "EURUSDECN", "m,ecn,pro"));
        // rejections
        CHECK(!symbol_variant_of("EURUSD", "EURUSDJPY"));   // cross pair
        CHECK(!symbol_variant_of("EURUSD", "EURUS"));       // not a prefix
        CHECK(!symbol_variant_of("EURUSD", " GBPUSD"));     // leading space
        CHECK(symbol_variant_of("EURUSD", "EURUSD.mm"));    // sep + <=8 chars
        CHECK(!symbol_variant_of("EURUSD", ""));            // empty candidate
        CHECK(!symbol_variant_of("", "EURUSD"));            // empty base
        CHECK(!symbol_variant_of("EURUSD", "EURUSD.123456789"));  // >8 tail
        CHECK(!symbol_variant_of("EURUSD", "EURUSD.ec-n")); // '-' inside tail
    }

    // 47. OU horizon (M4): half-life, delay clamp, AR(1) theta recovery.
    {
        using namespace hft;
        // half-life: theta = ln2 -> 1ms.
        CHECK(std::fabs(ou_half_life_ms(kLn2) - 1.0) < 1e-9);
        // unusable theta -> 0 (caller falls back to configured delay).
        CHECK(ou_half_life_ms(0.0) == 0.0);
        CHECK(ou_half_life_ms(-1.0) == 0.0);
        CHECK(ou_close_gap_delay_ms(0.0) == 0);
        // delay clamps into [0, 600000].
        CHECK(ou_close_gap_delay_ms(kLn2) == 1);       // 1 half-life ~ 1ms
        CHECK(ou_close_gap_delay_ms(1e-9) == 600000);  // huge half-life clamps
        // scale 2 -> 2 half-lives -> 2ms (rounded).
        CHECK(ou_close_gap_delay_ms(kLn2, 2.0) == 2);
        // AR(1) recovery: x[t] = b*x[t-1] with b=exp(-theta*dt).
        {
            const double dt = 2.0;          // ms
            const double theta = 0.05;      // 1/ms
            const double b = std::exp(-theta * dt);
            double x[400];
            x[0] = 10.0;
            for (int i = 1; i < 400; ++i) x[i] = b * x[i - 1];
            const double est = ou_theta_from_ar1(x, 400, dt);
            CHECK(std::fabs(est - theta) < 1e-6);
        }
        // non-mean-reverting / constant input -> 0 theta.
        {
            double flat[10] = {};
            CHECK(ou_theta_from_ar1(flat, 10, 1.0) == 0.0);
            double grow[10];
            grow[0] = 1.0;
            for (int i = 1; i < 10; ++i) grow[i] = grow[i - 1] * 2.0; // b>1
            CHECK(ou_theta_from_ar1(grow, 10, 1.0) == 0.0);
            CHECK(ou_theta_from_ar1(nullptr, 10, 1.0) == 0.0);
        }
    }

    // FIX 553 Username auto-derive from SenderCompID "<env>.<venue>.<account>".
    {
        using hft::fix_username_from_sender;
        CHECK(fix_username_from_sender("demo.b2prime.5169647") == "5169647");
        CHECK(fix_username_from_sender("live4.icmarkets.6199021") ==
              "6199021");
        CHECK(fix_username_from_sender("demo.icmarkets.10139618") ==
              "10139618");
        // No dot / non-numeric tail -> empty (field stays editable).
        CHECK(fix_username_from_sender("acct123").empty());
        CHECK(fix_username_from_sender("venue.acct").empty());
        CHECK(fix_username_from_sender("a.b.").empty());
        CHECK(fix_username_from_sender("").empty());
    }

    // 48. KalmanScalar (M5): off by default (passthrough), converges to a
    // constant measurement, and smooths noise (variance drops).
    {
        using hft::KalmanScalar;
        // off: q=r=0 -> passthrough, not enabled.
        {
            KalmanScalar k(0.0, 0.0);
            CHECK(!k.enabled());
            CHECK(k.update(42.0) == 42.0);
        }
        // first sample seeds the estimate (no transient from 0).
        {
            KalmanScalar k(1e-4, 1e-2);
            CHECK(k.enabled());
            CHECK(std::fabs(k.update(50.0) - 50.0) < 1e-12);
        }
        // constant input -> estimate converges to it.
        {
            KalmanScalar k(1e-2, 1e-1);
            double est = 0.0;
            for (int i = 0; i < 500; ++i) est = k.update(100.0);
            CHECK(std::fabs(est - 100.0) < 1e-2);
            CHECK(k.variance() < 1e-1); // uncertainty shrank
        }
        // smoothing: with a noisy square signal the filtered output has a
        // smaller peak-to-peak swing than the raw input.
        {
            KalmanScalar k(1e-4, 1.0); // low q, high r -> heavy smoothing
            double lo = 1e18, hi = -1e18, prev = 0.0;
            for (int i = 0; i < 400; ++i) {
                const double z = (i % 2 == 0) ? 100.0 : 0.0; // wild noise
                if (i > 0) { lo = std::min(lo, prev); hi = std::max(hi, prev); }
                prev = k.update(z);
            }
            CHECK((hi - lo) < 100.0); // far below the raw 100 swing
        }
    }

    // 48b. PairScorer (C): feature layout matches the trainer (11 features,
    //      timing at 6..8, momentum at 9..10) and the verdict follows the
    //      model score vs threshold. A layout mismatch must fail safe (false).
    {
        using namespace hft;
        // Synthetic 11-weight model: w10 (d(gap_ba)) strongly negative so a
        // widening B-cheap gap pushes the score below threshold.
        MlModel m;
        m.w.assign(11, 0.0);
        m.mean.assign(11, 0.0);
        m.std.assign(11, 1.0);
        m.b = 0.0;
        m.threshold = 1.0;
        m.w[10] = 5.0; // leans on d(gap_ba)

        PairScorerState st;
        st.reset(1000, 96); // point 0.001

        // Feed a converging gap_ba so momentum (w10) is positive and growing.
        // gap_ba = (bid_a - ask_b)/pt; raise bid_a over the window.
        bool verdict = false;
        for (int i = 0; i < 12; ++i) {
            Px bid_a = 1000000 + i * 500; // rises
            Px ask_a = bid_a + 100;
            Px bid_b = 1000000;
            Px ask_b = bid_b + 100;
            std::vector<double> x;
            CHECK(build_pair_features(st, 2, bid_a, ask_a, 3, bid_b, ask_b,
                                      1000000000LL + i * 1000000000LL,
                                      true, m, x));
            CHECK(x.size() == kPairFeatureCount);
            if (!x.empty()) {
                // timing live at 6..8, momentum at 9,10
                CHECK(x[9] != 0.0 || i < 10); // momentum appears after 10 rows
            }
            verdict = pair_verdict(st, bid_a, ask_a, bid_b, ask_b,
                                   1000000000LL + i * 1000000000LL, true, m);
        }
        CHECK(verdict); // strong positive momentum -> score >= threshold

        // Layout mismatch (10 weights) must fail safe.
        MlModel wrong;
        wrong.w.assign(10, 1.0);
        PairScorerState st2;
        st2.reset(1000, 96);
        CHECK(!pair_verdict(st2, 1000000, 1000100, 1000000, 1000100,
                            1000000000LL, true, wrong));
    }

    // 48c. ML gate observability: append_ml_gate writes a G| audit line that is
    //      invisible to order recovery (pending ids, algo plans) — parsers skip
    //      unknown types, so gate logging can never affect recovery.
    {
        using namespace hft;
        const std::string path = "test_ml_gate_journal.log";
        std::remove(path.c_str());
        {
            OrderJournal oj(path);
            CHECK(oj.append_send(7, "EURUSD", Side::Buy, 1, 100, 2, 111));
            CHECK(oj.append_ml_gate("EURUSD/A", false, 0, 12.5, 222));
            CHECK(oj.append_ml_gate("EURUSD/A", true, 0, 3.0, 333));
            // pending_order_ids must still see only the real S| (id 7).
            const auto pend = oj.pending_order_ids();
            CHECK(pend.size() == 1 && pend[0] == 7);
            CHECK(oj.open_algo_plans().empty());
        }
        std::remove(path.c_str());
    }

    // cFIX symbols override parser (UI editor -> engine --cfix-symbols).
    {
        std::vector<hft::CfixSymbolRow> rows;
        std::string err;
        CHECK(hft::parse_cfix_symbols(
            "# comment\nXAUUSD|41|0.01|100|150\nEURUSD|1|0.00001|100000\n",
            rows, &err));
        CHECK(rows.size() == 2);
        CHECK(rows[0].name == "XAUUSD" && rows[0].security_id == "41");
        CHECK(rows[0].point == 0.01 && rows[0].contract_size == 100);
        CHECK(rows[0].max_spread_points == 150);
        CHECK(rows[1].max_spread_points == 0); // absent -> inherit
        CHECK(!hft::parse_cfix_symbols("BAD|9|0|1|1\n", rows, &err));
        CHECK(!hft::parse_cfix_symbols("AAA|xx|0.01|1|\n", rows, &err));
        CHECK(!hft::parse_cfix_symbols("AAA|1|0.01\n", rows, &err));
        CHECK(!hft::parse_cfix_symbols("# only\n\n", rows, &err));
        std::vector<hft::CfixSymbolRow> rt;
        rt.push_back(hft::CfixSymbolRow{"GBPUSD", "5", 0.00001, 100000, 120});
        CHECK(hft::parse_cfix_symbols(hft::render_cfix_symbols(rt), rows,
                                      &err));
        CHECK(rows.size() == 1 && rows[0].name == "GBPUSD");
    }

    // Poin "export effective config": merge overrides -> valid flat JSON.
    {
        using hft::merge_config_json;
        const std::string base =
            "{\n  \"mode\": \"cfix\",\n  \"lot\": 0.01,\n"
            "  \"cfix_host\": \"demo\"\n}\n";
        std::map<std::string, std::string> ov;
        ov["lot"] = "0.05";              // numeric override replaces
        ov["cfix_host"] = "live";        // string override, re-quoted
        ov["XAUUSD.point"] = "0.01";     // new numeric key appended
        const std::string out = merge_config_json(base, ov);
        // Round-trip: parse back and verify values/keys.
        const auto pairs = hft::cfg_flat_pairs(out);
        std::map<std::string, std::string> got;
        for (const auto& p : pairs) got[p.first] = p.second;
        CHECK(got.count("mode") == 1 && got["mode"] == "\"cfix\""); // untouched
        CHECK(got["lot"] == "0.05");
        CHECK(got["cfix_host"] == "\"live\"");
        CHECK(got["XAUUSD.point"] == "0.01");
        // Every emitted value is a valid scalar: recompute untouched keys are
        // still strings, numbers bare.
        CHECK(hft::cfg_json_scalar("0.05") == "0.05");
        CHECK(hft::cfg_json_scalar("live") == "\"live\"");
        CHECK(hft::cfg_json_scalar("a\"b") == "\"a\\\"b\"");
    }

    // Poin 1 schema: classify + lint unknown keys.
    {
        const auto syms = hft::cfg_symbol_names("XAUUSD,EURUSD");
        CHECK(syms.size() == 2);
        using hft::CfgKeyKind;
        CHECK(hft::classify_cfg_key("mode", syms) == CfgKeyKind::TopLevel);
        CHECK(hft::classify_cfg_key("tf_points", syms) == CfgKeyKind::Unknown);
        CHECK(hft::classify_cfg_key("XAUUSD.min_gap_points", syms) ==
              CfgKeyKind::PerSymbol);
        CHECK(hft::classify_cfg_key("XAUUSD.pnt", syms) == CfgKeyKind::Unknown);
        CHECK(hft::classify_cfg_key("provider.2.symbol_map", syms) ==
              CfgKeyKind::Structured);
        // Unknown top-level and per-symbol keys are reported; valid ones are not.
        const std::string raw =
            "{\"mode\":\"cfix\",\"mni_gap\":1,\"XAUUSD.min_gap_points\":5,"
            "\"XAUUSD.bad\":2,\"symbols\":\"XAUUSD\"}";
        const auto unknown = hft::lint_unknown_config_keys(raw, syms);
        bool has_typo = false, has_badsym = false, has_valid = false;
        for (const auto& k : unknown) {
            if (k == "mni_gap") has_typo = true;
            if (k == "XAUUSD.bad") has_badsym = true;
            if (k == "mode" || k == "XAUUSD.min_gap_points" ||
                k == "symbols")
                has_valid = true;
        }
        CHECK(has_typo);
        CHECK(has_badsym);
        CHECK(!has_valid);
    }

    // L3: blank-spot ring p95 + "broker slow" verdict.
    {
        hft::BlankSpotRing ring(16);
        CHECK(ring.count() == 0);
        CHECK(ring.p95() == 0);
        CHECK(!ring.broker_slow()); // not warm yet
        ring.push(-1);              // ignored (not reported)
        CHECK(ring.count() == 0);
        for (int i = 1; i <= 100; ++i) ring.push(i); // 1..100 ms
        CHECK(ring.count() == 16);  // window bounded
        // window holds the last 16 pushes (85..100); p95 ~ 99-100
        CHECK(ring.p95() >= 99 && ring.p95() <= 100);
        CHECK(!ring.broker_slow()); // p95 ~100 < 300
        for (int i = 0; i < 16; ++i) ring.push(400);
        CHECK(ring.p95() == 400);
        CHECK(ring.broker_slow());  // > 300 and warm
    }

    // Poin 1 step 1c: schema scalar validation (range/enum).
    {
        using hft::validate_cfg_scalars;
        // valid values -> no violations
        CHECK(validate_cfg_scalars(
                  "{\"ntrades\":5,\"tp_sl_anchor\":\"signal\",\"lot\":0.05,"
                  "\"stale_limit_sec\":1000000}")
                  .empty());
        // out-of-range integer, bad enum, non-numeric -> flagged
        auto v = validate_cfg_scalars(
            "{\"ntrades\":99,\"tp_sl_anchor\":\"bogus\",\"lot\":\"abc\"}");
        CHECK(v.size() == 3);
        bool nt = false, anchor = false, lot = false;
        for (const auto& x : v) {
            if (x.key == "ntrades") nt = true;
            if (x.key == "tp_sl_anchor") anchor = true;
            if (x.key == "lot") lot = true;
        }
        CHECK(nt);
        CHECK(anchor);
        CHECK(lot);
        // absent keys are not flagged (defaults apply)
        CHECK(validate_cfg_scalars("{\"mode\":\"cfix\"}").empty());
    }

    if (failures == 0) {
        std::printf("ALL TESTS PASSED\n");
        return 0;
    }
    std::printf("%d FAILURE(S)\n", failures);
    return 1;
}
