// Roadmap P0 tests: order reaper, position journal, recovery plan rerouting,
// and EA AUDIT ticket-snapshot wire parsing.
#include "hft/ea_executor.hpp"
#include "hft/recovery.hpp"
#include "hft/tick_crypto.hpp"
#include "hft/fix_session.hpp"
#include "hft/market_data.hpp"
#include "hft/tick_writer.hpp"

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
        CHECK(j.append_close("XAUUSDs", 335410, 333));
        // torn tail must be ignored by load()
        std::FILE* f = std::fopen(p.c_str(), "ab");
        CHECK(f != nullptr);
        if (f) {
            std::fputs("O|XAUUSDs|99|B|1", f);
            std::fclose(f);
        }
        auto open = j.open_tickets();
        CHECK(open.size() == 1);
        CHECK(open.count(335410) == 0);
        CHECK(open.count(335716) == 1);
        CHECK(open.count(99) == 0);

        // Recovery plan against the terminal snapshot.
        TerminalSnapshot snap{};
        snap.venue_id = 2;
        snap.symbol   = "XAUUSDs";
        snap.complete = true;
        snap.tickets.push_back({335716, 1, 1, 358698000000LL}); // adopt
        snap.tickets.push_back({999999, 0, 1, 350000000000LL}); // unknown
        auto plan = build_recovery_plan(open, snap);
        CHECK(plan.adopt.size() == 1 && plan.adopt[0].ticket == 335716);
        CHECK(plan.close_unknown.size() == 1 &&
              plan.close_unknown[0].ticket == 999999);
        CHECK(plan.drop_stale.empty());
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

    if (failures == 0) {
        std::printf("ALL ROADMAP TESTS PASSED\n");
        return 0;
    }
    std::printf("%d FAILURE(S)\n", failures);
    return 1;
}
