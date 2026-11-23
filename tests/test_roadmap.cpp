// Roadmap P0 tests: order reaper, position journal, recovery plan rerouting,
// and EA AUDIT ticket-snapshot wire parsing.
#include "hft/ea_executor.hpp"
#include "hft/recovery.hpp"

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

    if (failures == 0) {
        std::printf("ALL ROADMAP TESTS PASSED\n");
        return 0;
    }
    std::printf("%d FAILURE(S)\n", failures);
    return 1;
}
