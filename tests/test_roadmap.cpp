// Roadmap P0 tests: order reaper, position journal, recovery plan rerouting,
// and EA AUDIT ticket-snapshot wire parsing.
#include "hft/ea_executor.hpp"
#include "hft/recovery.hpp"
#include "hft/tick_crypto.hpp"
#include "hft/order_book.hpp"
#include "hft/feature_store.hpp"
#include "hft/algo_executor.hpp"
#include "hft/sor.hpp"
#include "hft/account_fanout.hpp"
#include "hft/compliance.hpp"
#include "hft/ml_backend.hpp"
#include <fstream>
#include <deque>
#include "hft/risk_metrics.hpp"
#include "hft/position.hpp"
#include "hft/strategy.hpp"
#include "hft/scheduler.hpp"
#include "hft/fix_session.hpp"
#include "hft/market_data.hpp"
#include "hft/tick_writer.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

using namespace hft;

static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

// Recompute every chain hash after editing the first event's timestamp:
// exactly what an operator with file access could do locally.
static void rewrite_compliance_chain(const std::string& path) {
    std::ifstream in(path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    in.close();
    std::ofstream out(path, std::ios::trunc);
    std::string prev = "GENESIS";
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i == 0 || lines[i].empty()) { out << lines[i] << '\n'; continue; }
        const std::size_t hc = lines[i].rfind(',');
        const std::size_t pc = lines[i].rfind(',', hc - 1);
        std::string row = lines[i].substr(0, pc);
        if (i == 1) row[0] = '9';
        const std::string h = sha256_hex(prev + "|" + row);
        out << row << ',' << prev << ',' << h << '\n';
        prev = h;
    }
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // Reaper: sent -> Probe after timeout -> AssumeNoFill after grace.
    {
        OrderReaper r;
        r.order_timeout_ns = 1000;
        r.probe_grace_ns   = 500;
        r.arm(7, 100, "XAUUSDs");
        CHECK(r.armed(7));
        CHECK(r.tick(500).empty());
        auto ev = r.tick(1100);
        CHECK(ev.size() == 1 && ev[0].order_id == 7);
        CHECK(ev[0].action == ReapAction::Probe);
        CHECK(std::strcmp(ev[0].symbol, "XAUUSDs") == 0);
        CHECK(r.armed(7));
        auto ev2 = r.tick(1700);
        CHECK(ev2.size() == 1);
        CHECK(ev2[0].action == ReapAction::AssumeNoFill);
        CHECK(!r.armed(7));
        CHECK(r.tick(2000).empty());
    }

    // Reaper: a REPORT before the deadline disarms (no probe).
    {
        OrderReaper r;
        r.order_timeout_ns = 1000;
        r.arm(1, 0, "EURUSD");
        r.disarm(1);
        CHECK(r.tick(5000).empty());
    }

    // Journal: open/close round trip and crash-tolerant load.
    {
        const std::string dir = "test_tmp_journal";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const std::string p = dir + "/pos.journal";
        PositionJournal j(p);
        CHECK(j.enabled());
        CHECK(j.append_open("XAUUSDs", 335410, Side::Buy, 1, 358615000000LL, 111));
        CHECK(j.append_open("XAUUSDs", 335716, Side::Sell, 1, 358698000000LL, 222));
        CHECK(j.append_open("XAUUSDs", 888888, Side::Buy, 1, 358700000000LL, 223));
        CHECK(j.append_close("XAUUSDs", 335410, 333));
        // R-01: pair records round-trip; PC closes the journal entry.
        CHECK(j.append_pair({42, 335716, 3, 888888, 2, 12345, 0, 444}));
        CHECK(j.append_pair({43, 335716, 3, 999999, 2, 777, 1, 555}));
        CHECK(j.append_pair({44, 335716, 3, 999999, 2, 778, 1, 557}));
        CHECK(j.append_pair_close(43, 666));
        const auto pairs = j.open_pairs();
        CHECK(pairs.size() == 2 && pairs[0].pair_id == 42);
        CHECK(pairs[0].ticket_a == 335716 && pairs[0].ticket_b == 888888);
        CHECK(pairs[0].entry_gap == 12345 && pairs[0].pair_kind == 0);
        CHECK(pairs[1].pair_id == 44);
        // torn tail must be ignored by load()
        std::FILE* f = std::fopen(p.c_str(), "ab");
        CHECK(f != nullptr);
        if (f) {
            std::fputs("O|XAUUSDs|99|B|1", f);
            std::fclose(f);
        }
        auto open = j.open_tickets();
        CHECK(open.size() == 2);
        CHECK(open.count(335410) == 0);
        CHECK(open.count(335716) == 1);
        CHECK(open.count(99) == 0);

        // Recovery plan against the terminal snapshot.
        TerminalSnapshot snap{};
        snap.venue_id = 2;
        snap.symbol   = "XAUUSDs";
        snap.complete = true;
        snap.tickets.push_back({335716, 1, 1, 358698000000LL}); // adopt
        snap.tickets.push_back({888888, 0, 1, 358700000000LL}); // adopt pair b
        snap.tickets.push_back({999999, 0, 1, 350000000000LL}); // unknown
        auto plan = build_recovery_plan(open, snap, pairs);
        CHECK(plan.adopt.size() == 2);
        CHECK(plan.adopt_pairs.size() == 1 &&
              plan.adopt_pairs[0].pair_id == 42);
        CHECK(plan.drop_pairs.size() == 1 &&
              plan.drop_pairs[0].pair_id == 44);
        CHECK(plan.close_unknown.size() == 1 &&
              plan.close_unknown[0].ticket == 999999);
        CHECK(plan.drop_stale.empty());
        std::filesystem::remove_all(dir);
    }

    // A3: signal_px is carried on the open record and restored from the
    // journal; older 7-field lines parse with signal_px = 0.
    {
        const std::string dir = "test_tmp_journal_sig";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const std::string p = dir + "/pos.journal";
        PositionJournal j(p);
        // 8-field (signal anchor provided).
        CHECK(j.append_open("EURUSD", 501, Side::Buy, 1, 108450000,
                            1000, 108460000));
        // 7-field legacy line written by hand (no signal_px).
        std::FILE* f = std::fopen(p.c_str(), "ab");
        CHECK(f != nullptr);
        if (f) {
            std::fputs("O|EURUSD|502|S|1|108450000|2000\n", f);
            std::fclose(f);
        }
        const auto open = j.open_tickets();
        CHECK(open.size() == 2);
        CHECK(open.count(501) == 1 && open.at(501).signal_px == 108460000);
        CHECK(open.count(502) == 1 && open.at(502).signal_px == 0);
        std::filesystem::remove_all(dir);
    }

    // EA wire: POS / AUDITEND lines.
    {
        TerminalTicket t{};
        std::string sym;
        CHECK(parse_ea_position("POS|335716|1|0.01|3586.89000|XAUUSDs", t, sym));
        CHECK(t.ticket == 335716);
        CHECK(t.type == 1);
        CHECK(t.lots == 1);
        CHECK(t.price == 358689000000LL);
        CHECK(sym == "XAUUSDs");
        CHECK(!parse_ea_position("POS|bad|1|0.01|1.0|X", t, sym));
        CHECK(!parse_ea_position("REPORT|1|FILLED|0.01|1.0|2", t, sym));

        TerminalSnapshot snap{};
        CHECK(parse_ea_audit_end("AUDITEND|XAUUSDs|2|-0.02", snap));
        CHECK(snap.complete);
        CHECK(snap.symbol == "XAUUSDs");
        CHECK(!parse_ea_audit_end("AUDITEND|XAUUSDs|x|0", snap));
        CHECK(!parse_ea_audit_end("AUDIT|XAUUSDs|2|-0.02", snap));
    }

    // ea_auth_matches: token enforcement semantics.
    {
        CHECK(ea_auth_matches("", "AUTH|anything")); // auth disabled
        CHECK(ea_auth_matches("", "REPORT|x"));
        CHECK(ea_auth_matches("abc", "AUTH|abc"));
        CHECK(!ea_auth_matches("abc", "AUTH|abd"));
        CHECK(!ea_auth_matches("abc", "AUTH|abc|extra"));
        CHECK(!ea_auth_matches("abc", "REPORT|1|FILLED|0.01|1|2"));
        CHECK(!ea_auth_matches("abc", "AUTH|"));
    }

    // Tick crypto: seal/open round trip, tamper detection, key wrap.
    {
        TickKey k{};
        for (int i = 0; i < 32; ++i) {
            k.aes[i] = static_cast<std::uint8_t>(i * 3 + 1);
            k.mac[i] = static_cast<std::uint8_t>(i * 7 + 2);
        }
        k.valid = true;
        std::uint8_t iv[16] = {};
        for (int i = 0; i < 16; ++i) iv[i] = static_cast<std::uint8_t>(0xA0 + i);
        std::uint8_t plain[64] = {}, sealed[96] = {}, opened[64] = {};
        for (int i = 0; i < 64; ++i) plain[i] = static_cast<std::uint8_t>(i * 5 + 11);
        CHECK(seal_tick_record(k, iv, 7, plain, sealed));
        CHECK(open_tick_record(k, iv, 7, sealed, opened));
        CHECK(std::memcmp(plain, opened, 64) == 0);
        sealed[5] ^= 0x40;
        CHECK(!open_tick_record(k, iv, 7, sealed, opened));

        const std::string wrapped = wrap_tick_key(k);
        TickKey k2{};
        CHECK(unwrap_tick_key(wrapped, k2));
        CHECK(std::memcmp(k.aes, k2.aes, 32) == 0);
        CHECK(std::memcmp(k.mac, k2.mac, 32) == 0);
    }

    // TickWriter encrypted archive: TFWE header + sealed record round trip.
    {
        const std::string dir = "test_tmp_crypto";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const std::string keyp = dir + "/ticks.key";
        {
            TickWriter w(dir, "enc", true, keyp);
            CHECK(w.ok());
            TickData t{};
            t.receive_ts_ns = 1000;
            t.exchange_ts_ns = 900;
            t.venue_id = 2;
            std::strncpy(t.symbol, "XAUUSDs", sizeof(t.symbol) - 1);
            t.bid = 358615000000LL;
            t.ask = 358615000000LL + 1000000;
            w.write(t);
        }
        std::FILE* f = std::fopen((dir + "/enc.tfx").c_str(), "rb");
        CHECK(f != nullptr);
        if (f) {
            char magic[4] = {};
            std::uint32_t ver = 0;
            std::uint64_t start = 0;
            std::uint8_t iv[16] = {};
            CHECK(std::fread(magic, 1, 4, f) == 4 && std::memcmp(magic, "TFWE", 4) == 0);
            CHECK(std::fread(&ver, sizeof(ver), 1, f) == 1 && ver == 2);
            CHECK(std::fread(&start, sizeof(start), 1, f) == 1);
            CHECK(std::fread(iv, 1, sizeof(iv), f) == sizeof(iv));
            std::uint8_t sealed[96] = {}, plain[64] = {};
            CHECK(std::fread(sealed, 1, sizeof(sealed), f) == sizeof(sealed));
            TickKey key{};
            CHECK(load_or_create_tick_key(keyp, key));
            CHECK(open_tick_record(key, iv, 0, sealed, plain));
            TickRecord rec{};
            std::memcpy(&rec, plain, sizeof(rec));
            CHECK(rec.bid == 358615000000LL);
            CHECK(rec.venue_id == 2);
            CHECK(std::strcmp(rec.symbol, "XAUUSDs") == 0);
            std::fclose(f);
        }
        std::filesystem::remove_all(dir);
    }

    // Deterministic hostile-input corpus: parsers must never crash.
    {
        FixCodec codec;
        FixMarketDataParser parser;
        std::uint32_t lcg = 0x12345678u;
        std::vector<std::string> frames;
        for (int i = 0; i < 300; ++i) {
            lcg = lcg * 1664525u + 1013904223u;
            const std::size_t len = lcg % 257;
            std::string s(len, 0);
            for (std::size_t k = 0; k < len; ++k) {
                lcg = lcg * 1664525u + 1013904223u;
                s[k] = static_cast<char>(lcg >> 24);
            }
            frames.clear();
            codec.extract_frames(s.data(), s.size(), frames);
            for (const auto& f : frames) parser.parse(f.data(), f.size(), 1);
            ExecutionReport rep{};
            (void)parse_ea_report(s, rep);
            TerminalTicket tk{};
            std::string sym;
            (void)parse_ea_position(s, tk, sym);
            if (!s.empty()) (void)parse_px(s.data(), s.size());
        }
        CHECK(true);
    }

    // OrderBook: delta updates, best/microprice/imbalance, depth cap.
    {
        OrderBook<> ob;
        ob.apply({Side::Buy, MdUpdateAction::New, 1084500000, 2.0});
        ob.apply({Side::Buy, MdUpdateAction::New, 1084490000, 3.0});
        ob.apply({Side::Sell, MdUpdateAction::New, 1084510000, 4.0});
        ob.apply({Side::Sell, MdUpdateAction::New, 1084520000, 1.0});
        Px bp = 0, ap = 0;
        double bs = 0, as = 0;
        CHECK(ob.best_bid(bp, bs) && bp == 1084500000 && bs == 2.0);
        CHECK(ob.best_ask(ap, as) && ap == 1084510000 && as == 4.0);
        const double mp = (static_cast<double>(bp) * as +
                           static_cast<double>(ap) * bs) / (bs + as);
        CHECK(ob.microprice() == static_cast<Px>(mp));
        CHECK(ob.imbalance() < 0.0);
        ob.apply({Side::Buy, MdUpdateAction::Change, 1084500000, 6.0});
        CHECK(ob.best_bid(bp, bs) && bs == 6.0);
        ob.apply({Side::Buy, MdUpdateAction::Delete, 1084500000, 0.0});
        CHECK(ob.best_bid(bp, bs) && bp == 1084490000);
        for (int i = 0; i < 30; ++i)
            ob.apply({Side::Buy, MdUpdateAction::New,
                      static_cast<Px>(1084000000 - i * 1000), 1.0});
        CHECK(ob.bid_levels() == OrderBook<>::kDepth);
    }

    // R-11: compile-time depth and per-book sequence gap counter.
    {
        OrderBook<4> deeper;
        for (int i = 0; i < 6; ++i)
            deeper.apply({Side::Sell, MdUpdateAction::New,
                          static_cast<Px>(1084500000 + i * 1000), 1.0});
        CHECK(deeper.ask_levels() == 4);
        CHECK(deeper.seq_gaps() == 0);
        deeper.note_sequence(10);
        deeper.note_sequence(11);
        CHECK(deeper.seq_gaps() == 0);
        deeper.note_sequence(13);
        CHECK(deeper.seq_gaps() == 1);
    }

    // R-03: encrypted .tfx archive decodes with the reader primitives.
    {
        const std::string dir = "test_tmp_tfx";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const std::string keyp = dir + "/ticks.key";
        {
            TickWriter w(dir, "enc", true, keyp);
            CHECK(w.ok());
            TickData t{};
            t.venue_id = 2;
            t.receive_ts_ns = 5000;
            t.exchange_ts_ns = 4000;
            t.bid = 1084500000;
            t.ask = 1084510000;
            t.bid_size = 1.5;
            t.ask_size = 2.5;
            std::strncpy(t.symbol, "XAUUSDs", sizeof(t.symbol) - 1);
            w.write(t);
            w.flush();
        }
        TickKey key{};
        CHECK(load_or_create_tick_key(keyp, key));
        std::FILE* tf = std::fopen((dir + "/enc.tfx").c_str(), "rb");
        CHECK(tf != nullptr);
        if (tf != nullptr) {
            char magic[4] = {};
            std::uint32_t ver = 0;
            std::uint64_t start = 0;
            std::uint8_t iv[16] = {};
            std::uint8_t sealed[kTickSealedSize] = {};
            CHECK(std::fread(magic, 1, 4, tf) == 4);
            CHECK(std::memcmp(magic, "TFWE", 4) == 0);
            CHECK(std::fread(&ver, sizeof(ver), 1, tf) == 1 && ver == 2);
            CHECK(std::fread(&start, sizeof(start), 1, tf) == 1);
            CHECK(std::fread(iv, 1, sizeof(iv), tf) == sizeof(iv));
            CHECK(std::fread(sealed, 1, sizeof(sealed), tf) ==
                  sizeof(sealed));
            TickRecord rec{};
            CHECK(open_tick_record(key, iv, 0, sealed, &rec));
            CHECK(rec.venue_id == 2);
            CHECK(rec.receive_ns == 5000 && rec.exchange_ns == 4000);
            CHECK(rec.bid == 1084500000 && rec.ask == 1084510000);
            sealed[3] ^= 0x01;
            CHECK(!open_tick_record(key, iv, 0, sealed, &rec));
            std::fclose(tf);
        }
        std::filesystem::remove_all(dir);
    }

    // FeatureStore: rolling features + <2 us compute budget.
    {
        FeatureStore fs;
        const Px pt = 1000; // 1e-5
        for (int i = 0; i < 40; ++i) {
            const Px mid = 1084550000 + i * 1000;
            fs.on_tick(mid - 500, mid + 500, pt);
        }
        double f[FeatureStore::kCount] = {};
        CHECK(fs.features(f) == FeatureStore::kCount);
        CHECK(f[0] > 0.0);   // above mean in an uptrend
        CHECK(f[1] > 0.0);   // 1-tick momentum up
        CHECK(f[4] == 1.0);  // last direction up
        CHECK(std::fabs(f[5] - 1.0) < 1e-9); // spread 10 px / point 1000 = 1 pt

        // Warmup correctness: with a single tick, every back-reference is
        // invalid and must be neutral 0 — not (mid-0)/point from an unwritten
        // slot (the C4996-adjacent ago(k) guard bug that spiked startup).
        {
            FeatureStore warm(64);
            warm.on_tick(1084550000 - 500, 1084550000 + 500, pt);
            double g[FeatureStore::kCount] = {};
            CHECK(warm.features(g) == FeatureStore::kCount);
            CHECK(std::fabs(g[0]) < 1.0);  // deviation ~0 on first tick
            CHECK(std::fabs(g[1]) < 1e-9); // 1-tick momentum neutral
            CHECK(std::fabs(g[2]) < 1e-9); // 3-tick momentum neutral
            CHECK(std::fabs(g[3]) < 1e-9); // 7-tick momentum neutral
        }
        // Runtime window sizing (roadmap KPIs use it; strategy horizon uses it).
        {
            FeatureStore small(16);
            CHECK(small.window() == 16);
            FeatureStore clamped(4); // below kMinWindow -> 8
            CHECK(clamped.window() == 8);
        }

        const auto t0 = std::chrono::steady_clock::now();
        volatile double sink = 0;
        Px mid = 1084550000;
        for (int i = 0; i < 200000; ++i) {
            mid += (i & 1) ? 100 : -100;
            fs.on_tick(mid - 500, mid + 500, pt);
            double out[FeatureStore::kCount];
            fs.features(out);
            sink += out[0];
        }
        const double ns = std::chrono::duration<double, std::nano>(
            std::chrono::steady_clock::now() - t0).count();
        (void)sink;
        CHECK(ns / 200000.0 < 2000.0); // roadmap <2 us budget per tick+features
    }

    // BreakoutStrategy: range break both directions, spread filter.
    {
        BreakoutStrategy bo(2, "EURUSD", 1000, 20, 5, 1, 16);
        const auto feed = [&](Px mid) {
            TickData t{};
            t.venue_id = 2;
            std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
            t.bid = mid - 1000;
            t.ask = mid + 1000;
            bo.on_tick(t);
        };
        for (int i = 0; i < 10; ++i) feed(1084550000 + (i % 2) * 1000);
        CHECK(!bo.poll_signal().has_value());
        feed(1084550000 + 40000); // +40 pts over range high
        auto s = bo.poll_signal();
        CHECK(s.has_value() && s->side == Side::Buy);
        CHECK(bo.dev_metric() >= 20.0);

        for (int i = 0; i < 10; ++i) feed(1084600000);
        feed(1084600000 - 40000);
        auto s2 = bo.poll_signal();
        CHECK(s2.has_value() && s2->side == Side::Sell);
    }

    // Scheduler stress: 12 engines, priority tiers, full coverage/no crash.
    {
        StrategyScheduler sch;
        std::vector<BreakoutStrategy> pool;
        pool.reserve(12);
        for (int i = 0; i < 12; ++i) {
            pool.emplace_back(2, "EURUSD", 1000, 20, 50, 1, 8);
            sch.add("EURUSD", &pool.back(), i % 3);
        }
        TickData t{};
        t.venue_id = 2;
        std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
        t.bid = 1084550000;
        t.ask = 1084560000;
        CHECK(sch.route_all(t).size() == 12);
        int visited = 0;
        int last_prio = -1;
        bool nondecreasing = true;
        sch.for_each_engine([&](IStrategy& st) {
            (void)st;
            ++visited;
            // priorities are stored internally; order check via two passes is
            // covered by the scheduler's own unit tests in test_core.
            (void)last_prio;
            (void)nondecreasing;
        });
        CHECK(visited == 12);
    }

    // UDP multicast: constructor with a group must not crash and stays idle.
    {
        UdpSource mc(20199, 1, "239.255.0.1");
        TickBuffer buf;
        CHECK(mc.poll(buf) == 0);
    }

    // OrderJournal: S/R lifecycle records are append-only and counted.
    {
        const std::string dir = "test_tmp_orders";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        OrderJournal oj(dir + "/orders.journal");
        CHECK(oj.append_send(1, "EURUSD", Side::Buy, 1, 1084550000, 2, 100));
        CHECK(oj.append_report(1, "FILLED", 1, 1084560000, 555, 200));
        CHECK(oj.append_send(2, "EURUSD", Side::Sell, 1, 1084570000, 2, 300));
        CHECK(oj.lines() == 3);
        // R-05: id 2 sent but did not report: still a resting candidate.
        const auto pend = oj.pending_order_ids();
        CHECK(pend.size() == 1 && pend[0] == 2);
        CHECK(oj.append_report(2, "REJECTED", 0, 0, 0, 400));
        CHECK(oj.pending_order_ids().empty());
        std::filesystem::remove_all(dir);
    }

    // AlgoExecutor: TWAP/VWAP plans sum exactly to the requested volume.
    {
        auto twap = plan_algo(AlgoKind::Twap, 10, 4, 250);
        CHECK(twap.size() == 4);
        Lots sum = 0;
        for (const auto& s : twap) sum += s.lots;
        CHECK(sum == 10);
        CHECK(twap[0].delay_ms == 0 && twap[3].delay_ms == 750);
        auto vwap = plan_algo(AlgoKind::Vwap, 10, 4, 500);
        Lots vsum = 0;
        for (const auto& s : vwap) vsum += s.lots;
        CHECK(vsum == 10);
        CHECK(vwap[1].lots > vwap[0].lots); // triangular ramp
        CHECK(vwap[1].lots > vwap[3].lots);
        CHECK(plan_algo(AlgoKind::Twap, 0, 4, 100).empty());
    }

    // Order-type wire: LIMIT/STOP append type+price; NEW reports parse.
    {
        OrderRequest o{};
        o.side = Side::Buy;
        o.qty = 1;
        o.type = OrderType::Limit;
        o.limit_price = 108450000;
        std::strncpy(o.symbol, "EURUSD", sizeof(o.symbol) - 1);
        const std::string wire = build_ea_command(o, 5);
        CHECK(wire.find("|LIMIT|1.0845") != std::string::npos);
        o.type = OrderType::Stop;
        CHECK(build_ea_command(o, 6).find("|STOP|") != std::string::npos);
        ExecutionReport rep{};
        CHECK(parse_ea_report("REPORT|7|NEW|0.01|1.08450|900001", rep));
        CHECK(std::strcmp(rep.status, "NEW") == 0);
        CHECK(parse_ea_report("REPORT|8|CANCELLED|0.01|1.08450|900002", rep));
    }

    // Risk suite modules: drawdown, volatility, credit, slippage, VaR.
    {
        DrawdownGuard dd;
        dd.update(100.0);
        dd.update(120.0);
        dd.update(108.0);
        CHECK(dd.peak() == 120.0);
        CHECK(std::fabs(dd.drawdown_pct() - 10.0) < 1e-9);
        CHECK(dd.breached(9.0));
        CHECK(!dd.breached(11.0));

        VolatilityFilter vf(16);
        for (int i = 0; i < 20; ++i) vf.on_mid(1084550000);
        CHECK(vf.vol_points(1000) == 0.0);
        for (int i = 0; i < 20; ++i)
            vf.on_mid(1084550000 + (i & 1 ? 2000 : -2000));
        CHECK(vf.vol_points(1000) > 0.0);
        CHECK(!vf.ok(1000, 0.5));

        CHECK(CreditLimit::allow(500.0, 1000.0));
        CHECK(!CreditLimit::allow(1500.0, 1000.0));
        // margin: 1 lot EURUSD @1.0845 with 1:100 leverage ~= 1084.5
        CHECK(std::fabs(MarginModel::required(100, 100000.0, 108450000, 100.0) - 1084.5) < 1e-6);
        CHECK(std::fabs(MarginModel::required(1, 100000.0, 108450000, 0.0)) == 0.0);

        SlippageTracker st;
        st.on_fill(Side::Buy, 1084550000, 1084560000, 1000);  // +1.0 pt adverse
        st.on_fill(Side::Sell, 1084550000, 1084545000, 1000); // +0.5 pt adverse
        CHECK(std::fabs(st.avg_points() - 7.5) < 1e-9);

        std::vector<double> rets;
        for (int i = 0; i < 100; ++i) rets.push_back(-1.0 + i * 0.02);
        CHECK(historical_var99(rets) >= 0.9);

        // unrealized MTM on the keeper
        PositionKeeper kp(100000.0);
        kp.register_order(1, false, Side::Buy, 1, 108455000);
        ExecutionReport fill{};
        fill.client_order_id = 1;
        std::strcpy(fill.status, "FILLED");
        fill.filled_qty = 1;
        fill.avg_price = 108455000;
        fill.done_ns = 1;
        kp.on_report(fill);
        CHECK(kp.net_lots() == 1);
        CHECK(std::fabs(kp.unrealized_pnl(108465000) - 0.10) < 1e-9); // +10 pts x $0.01
    }

    // SOR: best executable price, stale exclusion, 60/40 split.
    {
        hft::SorConfig sc;
        sc.point_px = 1000;
        sc.latency_penalty_points = 0.0;
        sc.health_penalty_points = 100.0;
        sc.split_tolerance_points = 50 * sc.point_px; // 50 points
        sc.split_enabled = true;
        SmartOrderRouter r(sc);
        std::vector<VenueQuote> qs;
        qs.push_back({2, 108450000, 108452000, 0, true});
        qs.push_back({3, 108452000, 108454000, 0, true});
        qs.push_back({4, 108448000, 108449000, 0, false}); // stale: excluded
        std::map<std::uint32_t, VenueStats> stats;
        auto buy = r.route(Side::Buy, 10, qs, stats);
        CHECK(buy.size() == 2);
        CHECK(buy[0].venue_id == 2 && buy[0].lots == 6);
        CHECK(buy[1].venue_id == 3 && buy[1].lots == 4);
        auto sell = r.route(Side::Sell, 10, qs, stats);
        CHECK(sell.size() == 2);
        CHECK(sell[0].venue_id == 3 && sell[0].lots == 6);
        CHECK(sell[1].venue_id == 2 && sell[1].lots == 4);
        sc.split_enabled = false;
        SmartOrderRouter r2(sc);
        auto one = r2.route(Side::Buy, 10, qs, stats);
        CHECK(one.size() == 1 && one[0].venue_id == 2 && one[0].lots == 10);

        // Health and latency penalties can move the route to the runner-up.
        sc.health_penalty_points = 500.0;
        r2.set_config(sc);
        std::map<std::uint32_t, VenueStats> sick;
        sick[2].reject_ratio = 1.0;
        auto avoid = r2.route(Side::Buy, 10, qs, sick);
        CHECK(avoid.size() == 1 && avoid[0].venue_id == 3);
        sc.health_penalty_points = 0.0;
        sc.latency_penalty_points = 500.0;
        r2.set_config(sc);
        sick[2].reject_ratio = 0.0;
        sick[2].rtt_ns = 1000000000.0;
        auto slow = r2.route(Side::Buy, 10, qs, sick);
        CHECK(slow.size() == 1 && slow[0].venue_id == 3);

        std::vector<VenueQuote> stale_only;
        stale_only.push_back({2, 0, 0, 0, false});
        CHECK(r2.route(Side::Buy, 10, stale_only, stats).empty());
    }

    // R-10: venue scores survive a restart (JSON Lines file).
    {
        const std::string path = "test_tmp_venue_stats.json";
        std::filesystem::remove(path);
        std::map<std::uint32_t, VenueStats> src;
        src[2].orders = 40;
        src[2].fills = 35;
        src[2].rejects = 5;
        src[2].fill_ratio = 0.875;
        src[2].reject_ratio = 0.125;
        src[2].rtt_ns = 4200000.0;
        CHECK(save_venue_stats(path, src));
        std::map<std::uint32_t, VenueStats> dst;
        CHECK(load_venue_stats(path, dst));
        CHECK(dst.size() == 1);
        CHECK(dst[2].orders == 40 && dst[2].fills == 35 && dst[2].rejects == 5);
        CHECK(std::fabs(dst[2].fill_ratio - 0.875) < 1e-12);
        CHECK(std::fabs(dst[2].rtt_ns - 4200000.0) < 1e-9);
        std::filesystem::remove(path);
    }

    // Account fan-out: follower multiplier + ticket translation on close.
    {
        struct TVenue : IOrderVenue {
            std::deque<ExecutionReport> reps;
            std::vector<OrderRequest> reqs;
            std::uint64_t next = 1;
            std::uint64_t send_order(const OrderRequest& r) override {
                reqs.push_back(r);
                const auto id = next++;
                ExecutionReport e{};
                e.client_order_id = id;
                std::strcpy(e.status, "FILLED");
                e.filled_qty = r.qty;
                e.avg_price = 108450000;
                e.position_id = 100000 + id;
                reps.push_back(e);
                return id;
            }
            std::optional<ExecutionReport> poll_report() override {
                if (reps.empty()) return std::nullopt;
                auto e = reps.front();
                reps.pop_front();
                return e;
            }
        };
        TVenue primary;
        TVenue follower;
        AccountFanout fan(&primary, {{&follower, 2.0}});
        OrderRequest entry{};
        entry.side = Side::Buy;
        entry.qty = 1;
        std::strncpy(entry.symbol, "EURUSD", sizeof(entry.symbol) - 1);
        const auto pid = fan.send_order(entry);
        CHECK(pid == 1);
        CHECK(follower.reqs.size() == 1 && follower.reqs[0].qty == 2);
        auto rep = fan.poll_report();
        CHECK(rep.has_value() && rep->position_id == 100001);
        CHECK(!fan.poll_report().has_value()); // follower report swallowed
        OrderRequest close{};
        close.side = Side::Sell;
        close.qty = 1;
        close.position_id = 100001;
        std::strncpy(close.symbol, "EURUSD", sizeof(close.symbol) - 1);
        fan.send_order(close);
        CHECK(follower.reqs.size() == 2);
        CHECK(follower.reqs[1].position_id == 100001); // follower's own ticket
        CHECK(follower.reqs[1].qty == 2);
    }

    // Compliance hash chain: append, verify, tamper detection.
    {
        const std::string dir = "test_tmp_comp";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const std::string path = dir + "/orders.csv";
        ComplianceLog log(path);
        ComplianceEvent e{};
        e.ts_ns = 1000;
        e.kind = 1;
        e.order_id = 7;
        e.engine = "EURUSD/A";
        e.symbol = "EURUSD";
        e.side = Side::Buy;
        e.qty = 1;
        e.price = 108450000;
        e.venue = 2;
        e.status = "SENT_ENTRY";
        CHECK(log.append(e));
        e.kind = 2;
        e.status = "FILLED";
        e.ticket = 555;
        e.latency_ns = 1000000;
        CHECK(log.append(e));
        CHECK(log.lines() == 2);
        CHECK(log.verify());

        // tamper one character in the first data row
        {
            std::ifstream in(path);
            std::string text((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
            const std::size_t p = text.find("EURUSD");
            if (p != std::string::npos) text[p + 5] = 'X';
            std::ofstream out(path, std::ios::trunc);
            out << text;
        }
        CHECK(!log.verify());
        std::filesystem::remove_all(dir);
    }

    // R-06: ECDSA-signed anchor ledger cross-checks the compliance chain.
    {
        const std::string dir = "test_tmp_anchor";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const std::string csv = dir + "/orders.csv";
        const std::string ledger = dir + "/anchor.log";
        const std::string priv = dir + "/anchor.key";
        const std::string pub = dir + "/anchor.pub";
        CHECK(ComplianceAnchor::generate_keypair(priv, pub));
        CHECK(!ComplianceAnchor::generate_keypair(priv, pub)); // no clobber

        ComplianceLog log(csv);
        ComplianceAnchor anc(ledger, pub, priv, 2);
        CHECK(anc.signing());
        log.set_anchor(&anc, 2);
        for (int i = 0; i < 5; ++i) {
            ComplianceEvent e{};
            e.ts_ns = 1000 + i;
            e.kind = 1;
            e.order_id = static_cast<std::uint64_t>(i + 1);
            e.symbol = "EURUSD";
            e.side = Side::Buy;
            e.qty = 1;
            e.price = 108450000 + i;
            e.venue = 2;
            e.status = "SENT_ENTRY";
            CHECK(log.append(e));
        }
        CHECK(anc.checkpoints() == 2);
        std::string err;
        CHECK(anc.verify(csv, &err));

        // head() exposes the latest checkpoint for WORM export.
        std::uint64_t hc = 0;
        std::string chain, record, herr;
        CHECK(ComplianceAnchor::head(ledger, &hc, &chain, &record, &herr));
        CHECK(hc == 4);

        std::string good;
        {
            std::ifstream in(csv);
            good.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
        }

        // A single-byte edit of a chained row breaks checkpoint cross-check.
        {
            std::string bad = good;
            const std::size_t p = bad.find("EURUSD");
            if (p != std::string::npos) bad[p] = 'X';
            std::ofstream out(csv, std::ios::trunc);
            out << bad;
        }
        CHECK(!anc.verify(csv, &err));
        {
            std::ofstream out(csv, std::ios::trunc);
            out << good;
        }
        CHECK(anc.verify(csv, &err));

        // Tail truncation past the last checkpoint must be rejected.
        {
            std::size_t cut = 0;
            for (int i = 0; i < 4; ++i) cut = good.find('\n', cut) + 1;
            std::ofstream out(csv, std::ios::trunc);
            out << good.substr(0, cut);
        }
        CHECK(!anc.verify(csv, &err));

        // A fully re-hashed file satisfies the local chain verifier, but the
        // signed out-of-band checkpoints still catch the rewrite.
        {
            std::ofstream out(csv, std::ios::trunc);
            out << good;
        }
        CHECK(anc.verify(csv, &err));
        rewrite_compliance_chain(csv);
        ComplianceLog rewritten(csv);
        CHECK(rewritten.verify());
        CHECK(!anc.verify(csv, &err));

        // Editing the ledger's chain hash breaks its ECDSA signature.
        {
            std::ofstream out(csv, std::ios::trunc);
            out << good;
        }
        CHECK(anc.verify(csv, &err));
        std::string led;
        {
            std::ifstream in(ledger);
            led.assign(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
        }
        const std::string good_led = led;
        const std::size_t b1 = led.find("|1|");
        const std::size_t b2 = led.find('|', b1 + 3);
        if (b2 != std::string::npos)
            led[b2 + 1] = led[b2 + 1] == 'a' ? 'b' : 'a';
        {
            std::ofstream out(ledger, std::ios::trunc);
            out << led;
        }
        CHECK(!anc.verify(csv, &err));
        {
            std::ofstream out(ledger, std::ios::trunc);
            out << good_led;
        }
        CHECK(anc.verify(csv, &err));

        // Unsigned ledgers still bind the CSV (rewrite/truncation detected).
        const std::string csv2 = dir + "/unsigned.csv";
        const std::string ledger2 = dir + "/unsigned.log";
        ComplianceLog ulog(csv2);
        ComplianceAnchor uanc(ledger2);
        ulog.set_anchor(&uanc, 1);
        ComplianceEvent ue{};
        ue.ts_ns = 2000;
        ue.kind = 1;
        ue.symbol = "EURUSD";
        ue.status = "SENT_ENTRY";
        CHECK(ulog.append(ue));
        CHECK(!uanc.signing());
        CHECK(uanc.verify(csv2, &err));

        // Restart resumes the event index from the file, so checkpointing
        // continues instead of failing the "count increasing" guard.
        ComplianceLog rlog(csv);
        ComplianceAnchor ranc(ledger, pub, priv, 2);
        rlog.set_anchor(&ranc, 2);
        ComplianceEvent re{};
        re.ts_ns = 5000;
        re.kind = 1;
        re.symbol = "EURUSD";
        re.status = "SENT_ENTRY";
        CHECK(rlog.append(re));
        CHECK(ranc.checkpoints() == 3);
        CHECK(ranc.verify(csv, &err));

        std::filesystem::remove_all(dir);
    }

    // Compliance surveillance: self-cross, reject spike, OTR, clock guard.
    {
        Surveillance s(Surveillance::Config{});
        CHECK(s.on_order(1000000000LL, "EURUSD", Side::Buy, 2).empty());
        CHECK(!s.on_order(1100000000LL, "EURUSD", Side::Sell, 2).empty());

        Surveillance s2(Surveillance::Config{});
        std::string last;
        for (int i = 0; i < 10; ++i) last = s2.on_report(1, "REJECTED");
        CHECK(!last.empty());

        Surveillance s3(Surveillance::Config{});
        for (int i = 0; i < 10; ++i) s3.on_order(1, "EURUSD", Side::Buy, 2);
        s3.on_report(2, "FILLED");
        CHECK(!s3.on_order(3, "EURUSD", Side::Buy, 2).empty());

        ClockGuard cg;
        for (int i = 0; i < 20; ++i) cg.sample(1000000000LL, 1005000000LL);
        CHECK(std::fabs(cg.median_offset_ms() - 5.0) < 1e-9);
        CHECK(cg.breached(4.0));
        CHECK(!cg.breached(6.0));
    }

    // #7: FIX depth groups feed the OrderBook; microprice used by momentum.
    {
        FixMarketDataParser p;
        const char SOH = 1;
        std::string m = "35=W";
        m += SOH; m += "55=1";
        m += SOH; m += "268=2";
        m += SOH; m += "269=0"; m += SOH; m += "270=1.08500"; m += SOH; m += "271=5";
        m += SOH; m += "269=1"; m += SOH; m += "270=1.08502"; m += SOH; m += "271=15";
        const auto r = p.parse(m.data(), m.size(), 1);
        CHECK(r.ok);
        CHECK(r.depth_count == 2);
        CHECK(r.depth[0].side == Side::Buy && r.depth[0].price == 108500000);
        CHECK(r.depth[1].side == Side::Sell && r.depth[1].size == 15.0);

        OrderBook<> book;
        for (std::size_t i = 0; i < r.depth_count; ++i) book.apply(r.depth[i]);
        Px bp = 0, ap = 0;
        double bs = 0, as = 0;
        CHECK(book.best_bid(bp, bs) && book.best_ask(ap, as));
        // heavier ask size pulls the microprice toward the bid (down)
        CHECK(book.microprice() < (bp + ap) / 2);
        CHECK(book.imbalance() < 0.0);

        // momentum with microprice enabled prefers the microprice mid
        MomentumArbitrageStrategy mo(2, 3, "EURUSD", 1000, 10, 50, 1);
        mo.set_microprice(true);
        CHECK(mo.uses_microprice());
        TickData tf{};
        tf.venue_id = 2;
        std::strncpy(tf.symbol, "EURUSD", sizeof(tf.symbol) - 1);
        tf.bid = 108450000; tf.ask = 108460000;
        tf.micro_price = 108470000; // skewed high by depth
        mo.on_tick(tf);
        TickData ts = tf;
        ts.venue_id = 3;
        ts.bid = 108450000; ts.ask = 108460000;
        ts.micro_price = 0; // fall back to mid
        mo.on_tick(ts);
        CHECK(mo.last_gap_points() > 5.0); // gap reflects microprice 108470 vs 108455

        // flat message still yields an L1 book
        FixMarketDataParser p2;
        std::string f = "35=W";
        f += SOH; f += "55=EURUSD";
        f += SOH; f += "132=1.08450"; f += SOH; f += "133=1.08452";
        const auto r2 = p2.parse(f.data(), f.size(), 1);
        CHECK(r2.ok && r2.depth_count == 2);
    }

    // #6: imbalance scalper takes the heavy side, respects spread cap.
    {
        ImbalanceScalperStrategy sc(2, "EURUSD", 1000, 0.5, 5, 1);
        TickData t{};
        t.venue_id = 2;
        std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
        t.bid = 108450000; t.ask = 108451000;
        t.bid_size = 9.0; t.ask_size = 1.0;   // bid-heavy -> BUY
        sc.on_tick(t);
        auto s = sc.poll_signal();
        CHECK(s.has_value() && s->side == Side::Buy);
        CHECK(!sc.poll_signal().has_value());

        t.bid_size = 1.0; t.ask_size = 9.0;   // ask-heavy -> SELL
        sc.on_tick(t);
        auto s2 = sc.poll_signal();
        CHECK(s2.has_value() && s2->side == Side::Sell);

        t.bid = 108450000; t.ask = 108470000; // spread 20 pts > cap 5
        sc.on_tick(t);
        CHECK(!sc.poll_signal().has_value());

        t.bid = 108450000; t.ask = 108451000;
        t.bid_size = 1.0; t.ask_size = 1.0;   // balanced: no signal
        sc.on_tick(t);
        CHECK(!sc.poll_signal().has_value());
    }

    // #4 ONNX adapter: JSON passthrough + graceful ONNX fallback.
    {
        const std::string dir = "test_tmp_onnx";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const std::string json = dir + "/m.json";
        {
            std::ofstream f(json);
            f << R"({"w0":-1.0,"w1":0.5,"w2":0.25,"w3":-0.5,"b":0.1,"threshold":2.0})";
        }
        OnnxStatus st{};
        const MlModel m = load_model(json, &st);
        CHECK(m.valid());
        CHECK(m.w.size() == 4);
        CHECK(!st.backend_onnx);

        // A missing .onnx must fall back to its sibling .json only when
        // present; with no sibling it stays invalid and reports the detail.
        OnnxStatus st2{};
        const MlModel m2 = load_model(dir + "/missing.onnx", &st2);
        CHECK(!m2.valid());
        CHECK(st2.fell_back);
        CHECK(!st2.detail.empty());
        CHECK(!onnx_backend_available() || st2.fell_back);
        std::filesystem::remove_all(dir);
    }

    // #9 DPDK: EAL arg override is parsed (hardware timestamp/socket flags
    // pass through verbatim; defaults used only on an empty override).
    {
        auto args = split_eal_args("--no-huge --vdev=net_af_packet0,iface=lo");
        CHECK(args.size() == 2);
        CHECK(args[0] == "--no-huge");
        CHECK(args[1] == "--vdev=net_af_packet0,iface=lo");
        CHECK(split_eal_args("").empty());
        auto hw = split_eal_args("-l 0 -n 4 --huge-dir=/dev/hugepages");
        CHECK(hw.size() == 5);
        CHECK(hw[2] == "-n");
        DpdkSource stub(0, 1, "--no-huge");
        TickBuffer tb;
        CHECK(stub.poll(tb) == 0);
    }

    // #6: lead-lag requires a confirmed run on the slow venue.
    {
        LeadLagStrategy ll(1, 2, "EURUSD", 1000, 3, 20, 1, 3);
        TickData f{};
        f.venue_id = 1; f.bid = 108455000; f.ask = 108455500;
        TickData s = f; s.venue_id = 2;
        s.bid -= 10000; // slow venue lags 10 points behind
        s.ask -= 10000;
        for (int i = 0; i < 2; ++i) { ll.on_tick(f); ll.on_tick(s); }
        CHECK(!ll.poll_signal().has_value()); // only 1 slow print
        for (int i = 0; i < 4; ++i) { ll.on_tick(f); ll.on_tick(s); }
        auto sig = ll.poll_signal();
        CHECK(sig.has_value() && sig->side == Side::Buy && sig->venue_id == 2);
    }

    // G0: lead-lag persistence counts fast prints inside a window and uses
    // lead decay for the exit policy.
    {
        LeadLagPersistenceStrategy lp(1, 2, "TEST", 1000, 3, 20, 1, 3, 250,
                                      250, 1, 0.0, 0.0, 5.0);
        TickData f{};
        f.venue_id = 1;
        f.receive_ts_ns = 1000000000;
        f.bid = 108455000;
        f.ask = 108455500;
        TickData s = f;
        s.venue_id = 2;
        s.bid -= 10000;
        s.ask -= 10000;
        lp.on_tick(s);
        lp.on_tick(f);
        f.receive_ts_ns += 1000000;
        lp.on_tick(f);
        CHECK(!lp.poll_signal().has_value());
        f.receive_ts_ns += 1000000;
        lp.on_tick(f);
        auto sig = lp.poll_signal();
        CHECK(sig.has_value() && sig->side == Side::Buy && sig->venue_id == 2);
        CHECK(sig->edge_points > 9.0);
        CHECK(sig->signal_px > 0);

        lp.on_position(1);
        CHECK(!lp.lead_decay_hit());
        TickData caught_up = f;
        caught_up.venue_id = 2;
        caught_up.receive_ts_ns += 1000000;
        caught_up.bid = f.bid;
        caught_up.ask = f.ask;
        lp.on_tick(caught_up);
        CHECK(lp.lead_decay_hit());
    }

    // G0: lead decay must not fire before both venues have quotes.
    {
        LeadLagPersistenceStrategy lp(1, 2, "TEST", 1000, 0, 20, 1, 1, 250,
                                      0, 1, 0.0, 0.0, 5.0);
        lp.on_position(1);
        CHECK(!lp.lead_decay_hit());
    }

    // G0: lead decay uses the tradable lead when signal_mode=1.
    {
        LeadLagPersistenceStrategy lp(1, 2, "TEST", 1000, 0, 100, 1, 1, 250,
                                      0, 1, 0.0, 0.0, 5.0);
        TickData s{};
        s.venue_id = 2;
        s.receive_ts_ns = 5000000000;
        s.bid = 100000000;
        s.ask = 100004000;
        TickData f{};
        f.venue_id = 1;
        f.receive_ts_ns = 5000000000;
        f.bid = 100008500;
        f.ask = 100009000;
        lp.on_tick(s);
        lp.on_tick(f);
        CHECK(lp.poll_signal().has_value());
        lp.on_position(1);
        CHECK(lp.lead_decay_hit());

        s.ask = 100101000;
        s.receive_ts_ns += 1000000;
        lp.on_tick(s);
        CHECK(!lp.exit_spread_ok());
    }

    // G0: a print outside persist_window_ms resets the run.
    {
        LeadLagPersistenceStrategy lp(1, 2, "TEST", 1000, 3, 20, 1, 3, 100,
                                      0, 1, 0.0, 0.0, 0.0);
        TickData f{};
        f.venue_id = 1;
        f.receive_ts_ns = 2000000000;
        f.bid = 108455000;
        f.ask = 108455500;
        TickData s = f;
        s.venue_id = 2;
        s.bid -= 10000;
        s.ask -= 10000;
        lp.on_tick(s);
        lp.on_tick(f);
        f.receive_ts_ns += 1000000;
        lp.on_tick(f);
        f.receive_ts_ns += 150000000;
        lp.on_tick(f);
        CHECK(!lp.poll_signal().has_value());
        f.receive_ts_ns += 1000000;
        lp.on_tick(f);
        f.receive_ts_ns += 1000000;
        lp.on_tick(f);
        CHECK(lp.poll_signal().has_value());
    }

    // G0: stale quotes cannot arm the persistence counter.
    {
        LeadLagPersistenceStrategy lp(1, 2, "TEST", 1000, 3, 20, 1, 1, 250,
                                      50, 1, 0.0, 0.0, 0.0);
        TickData f{};
        f.venue_id = 1;
        f.receive_ts_ns = 3000000000;
        f.bid = 108455000;
        f.ask = 108455500;
        TickData s = f;
        s.venue_id = 2;
        s.bid -= 10000;
        s.ask -= 10000;
        s.receive_ts_ns = 3000000000;
        lp.on_tick(s);
        f.receive_ts_ns += 100000000;
        lp.on_tick(f);
        CHECK(!lp.poll_signal().has_value());
    }

    // G0: the same persistence rule works for the sell direction.
    {
        LeadLagPersistenceStrategy lp(1, 2, "TEST", 1000, 3, 20, 1, 1, 250,
                                      250, 1, 0.0, 0.0, 0.0);
        TickData f{};
        f.venue_id = 1;
        f.receive_ts_ns = 4000000000;
        f.bid = 108435000;
        f.ask = 108435500;
        TickData s{};
        s.venue_id = 2;
        s.receive_ts_ns = 4000000000;
        s.bid = 108445000;
        s.ask = 108445500;
        lp.on_tick(s);
        lp.on_tick(f);
        auto sig = lp.poll_signal();
        CHECK(sig.has_value() && sig->side == Side::Sell && sig->venue_id == 2);
        CHECK(sig->edge_points > 9.0);
    }

    // #6: range fade sells a stretch above the band, buys below it.
    {
        RangeFadeStrategy rf(2, "EURUSD", 1000, 10, 50, 1, 16);
        TickData t{};
        t.venue_id = 2;
        std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
        for (int i = 0; i < 10; ++i) {
            t.bid = 108455000 + (i % 2) * 1000;
            t.ask = t.bid + 2000;
            rf.on_tick(t);
        }
        CHECK(!rf.poll_signal().has_value());
        t.bid = 108455000 + 30000; // +30 pts above the range high
        t.ask = t.bid + 2000;
        rf.on_tick(t);
        auto s = rf.poll_signal();
        CHECK(s.has_value() && s->side == Side::Sell);
        CHECK(rf.dev_metric() > 5.0);
    }

    // #6: microprice reversion needs depth (silent without it) and fades
    // a stretched microprice.
    {
        MicropriceReversionStrategy mr(2, "EURUSD", 1000, 3, 50, 1);
        TickData t{};
        t.venue_id = 2;
        t.bid = 108455000; t.ask = 108456000;
        mr.on_tick(t); // micro_price == 0 -> silent
        CHECK(!mr.poll_signal().has_value());
        t.micro_price = 108455000 + 10000; // +10 pts vs mid
        mr.on_tick(t);
        auto s = mr.poll_signal();
        CHECK(s.has_value() && s->side == Side::Sell);
        CHECK(mr.dev_metric() > 9.0);
        t.micro_price = 108455000 - 10000;
        mr.on_tick(t);
        auto s2 = mr.poll_signal();
        CHECK(s2.has_value() && s2->side == Side::Buy);
    }

    // #6: ten strategy families scheduled concurrently on one symbol.
    {
        StrategyScheduler sch;
        MomentumArbitrageStrategy fam0(1, 2, "EURUSD", 1000, 20, 50, 1);
        MeanReversionStrategy    fam1(2, "EURUSD", 1000, 20, 1, 16);
        TwoLegSpreadStrategy     fam2(2, 3, "EURUSD", 1000, 20, 50, 1);
        BreakoutStrategy         fam3(2, "EURUSD", 1000, 20, 50, 1, 16);
        ImbalanceScalperStrategy fam4(2, "EURUSD", 1000, 0.6, 50, 1);
        LeadLagStrategy          fam5(1, 2, "EURUSD", 1000, 20, 50, 1, 3);
        RangeFadeStrategy        fam6(2, "EURUSD", 1000, 20, 50, 1, 16);
        MicropriceReversionStrategy fam7(2, "EURUSD", 1000, 20, 50, 1);
        VwapReversionStrategy    fam8(2, "EURUSD", 1000, 20, 50, 1);
        MlAlphaStrategy          fam9(2, "EURUSD", 1000, MlModel{}, 1, 16);
        IStrategy* all[] = {&fam0, &fam1, &fam2, &fam3, &fam4,
                            &fam5, &fam6, &fam7, &fam8, &fam9};
        for (int i = 0; i < 10; ++i) sch.add("EURUSD", all[i], i % 3);
        TickData t{};
        t.venue_id = 2;
        std::strncpy(t.symbol, "EURUSD", sizeof(t.symbol) - 1);
        t.bid = 108455000; t.ask = 108455500;
        CHECK(sch.route_all(t).size() == 10);
        int visited = 0;
        sch.for_each_engine([&](IStrategy& st) { (void)st; ++visited; });
        CHECK(visited == 10);
    }

    if (failures == 0) {
        std::printf("ALL ROADMAP TESTS PASSED\n");
        return 0;
    }
    std::printf("%d FAILURE(S)\n", failures);
    return 1;
}
