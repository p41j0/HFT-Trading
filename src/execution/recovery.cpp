#include "hft/recovery.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace hft {

namespace {

// MP-04: durability. ofstream only flushes to the OS, not to disk, so a crash
// right after an order could lose the last journal line and mis-drive recovery.
// We now fflush + fsync (POSIX) / _commit (Windows) each append. Journals are
// written per order/close (not per tick), so this is low-frequency; it can be
// disabled with HFT_JOURNAL_SYNC=0 if throughput ever matters.
bool journal_sync_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("HFT_JOURNAL_SYNC");
        return !(e != nullptr && e[0] == '0');
    }();
    return on;
}

bool append_line(const std::string& path, const std::string& line) {
    if (path.empty()) return false;
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, ec); // ignore ec
    std::FILE* f = std::fopen(path.c_str(), "ab");
    if (f == nullptr) return false;
    bool ok = std::fwrite(line.data(), 1, line.size(), f) == line.size();
    ok = (std::fputc('\n', f) != EOF) && ok;
    ok = (std::fflush(f) == 0) && ok;
    if (ok && journal_sync_enabled()) {
#ifdef _WIN32
        ok = _commit(_fileno(f)) == 0;
#else
        ok = ::fsync(::fileno(f)) == 0;
#endif
    }
    std::fclose(f);
    return ok;
}

std::vector<std::string> split_pipe(const std::string& line) {
    std::vector<std::string> f;
    std::size_t start = 0;
    while (true) {
        const std::size_t bar = line.find('|', start);
        if (bar == std::string::npos) {
            f.push_back(line.substr(start));
            break;
        }
        f.push_back(line.substr(start, bar - start));
        start = bar + 1;
    }
    return f;
}

} // namespace

bool OrderJournal::append_algo_plan(const std::string& engine,
                                    const std::string& kind, Lots total,
                                    int slices, int interval_ms, Nanos ts) {
    std::string line = "A|";
    line += engine;
    line += '|';
    line += kind;
    line += "|0|";
    line += std::to_string(total);
    line += '|';
    line += std::to_string(slices);
    line += '|';
    line += std::to_string(interval_ms);
    line += '|';
    line += std::to_string(ts);
    return append_line(path_, line);
}

bool OrderJournal::append_algo_done(const std::string& engine,
                                    const char* reason, Nanos ts) {
    std::string line = "D|";
    line += engine;
    line += '|';
    line += reason != nullptr ? reason : "?";
    line += '|';
    line += std::to_string(ts);
    return append_line(path_, line);
}

bool OrderJournal::append_ml_gate(const std::string& engine, bool allow,
                                  int kind, double gap_points, Nanos ts) {
    // "G|<engine>|<A|V>|<kind>|<gap_pts>|<ts>" — audit of the cross-venue ML
    // gate. Not read by any recovery path (unknown type is skipped).
    std::string line = "G|";
    line += engine;
    line += allow ? "|A|" : "|V|";
    line += std::to_string(kind);
    line += '|';
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", gap_points);
    line += buf;
    line += '|';
    line += std::to_string(ts);
    return append_line(path_, line);
}

std::vector<std::string> OrderJournal::open_algo_plans() const {
    std::vector<std::string> out;
    if (path_.empty()) return out;
    std::ifstream f(path_);
    if (!f) return out;
    std::map<std::string, std::string> open;
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("A|", 0) == 0) {
            const auto fld = split_pipe(line);
            if (fld.size() >= 2) open[fld[1]] = line;
        } else if (line.rfind("D|", 0) == 0) {
            const auto fld = split_pipe(line);
            if (fld.size() >= 2) open.erase(fld[1]);
        }
    }
    for (const auto& [eng, rec] : open) {
        (void)eng;
        out.push_back(rec);
    }
    return out;
}

std::vector<std::uint64_t> OrderJournal::pending_order_ids() const {
    std::vector<std::uint64_t> out;
    if (path_.empty()) return out;
    std::ifstream f(path_);
    if (!f) return out;
    std::map<std::uint64_t, bool> live;
    std::string line;
    while (std::getline(f, line)) {
        const auto fld = split_pipe(line);
        if (fld.size() < 2) continue;
        const auto id = std::strtoull(fld[1].c_str(), nullptr, 10);
        if (fld[0] == "S") {
            live[id] = true;
        } else if (fld[0] == "X") {
            live.erase(id);
        } else if (fld[0] == "R" && fld.size() >= 3) {
            const std::string& st = fld[2];
            if (st == "FILLED" || st == "REJECTED" || st == "CANCELLED" ||
                st == "CANCELED" || st == "EXPIRED")
                live.erase(id);
        }
    }
    for (const auto& [id, on] : live) {
        (void)on;
        out.push_back(id);
    }
    return out;
}

bool PositionJournal::append_open(const std::string& symbol,
                                  std::uint64_t ticket, Side side, Lots lots,
                                  Px price, Nanos ts, Px signal_px) {
    std::string line = "O|";
    line += symbol;
    line += '|';
    line += std::to_string(ticket);
    line += side == Side::Buy ? "|B|" : "|S|";
    line += std::to_string(lots);
    line += '|';
    line += std::to_string(price);
    line += '|';
    line += std::to_string(ts);
    // A3: append-only 8th field. Older readers ignore it; older lines (7
    // fields) parse with signal_px = 0.
    line += '|';
    line += std::to_string(signal_px);
    return append_line(path_, line);
}

bool PositionJournal::append_close(const std::string& symbol,
                                   std::uint64_t ticket, Nanos ts) {
    std::string line = "C|";
    line += symbol;
    line += '|';
    line += std::to_string(ticket);
    line += '|';
    line += std::to_string(ts);
    return append_line(path_, line);
}

bool PositionJournal::append_pair(const PairRecord& p) {
    if (p.ticket_a == 0 || p.ticket_b == 0) return false;
    std::string line = "P|";
    line += std::to_string(p.pair_id);
    line += '|';
    line += std::to_string(p.ticket_a);
    line += '|';
    line += std::to_string(p.venue_a);
    line += '|';
    line += std::to_string(p.ticket_b);
    line += '|';
    line += std::to_string(p.venue_b);
    line += '|';
    line += std::to_string(p.entry_gap);
    line += '|';
    line += std::to_string(p.pair_kind);
    line += '|';
    line += std::to_string(p.ts_ns);
    return append_line(path_, line);
}

bool PositionJournal::append_pair_close(std::uint64_t pair_id, Nanos ts) {
    std::string line = "PC|";
    line += std::to_string(pair_id);
    line += '|';
    line += std::to_string(ts);
    return append_line(path_, line);
}

std::vector<PairRecord> PositionJournal::open_pairs() const {
    std::vector<PairRecord> out;
    if (path_.empty()) return out;
    std::ifstream f(path_);
    if (!f) return out;
    std::map<std::uint64_t, PairRecord> open;
    std::string line;
    while (std::getline(f, line)) {
        const auto fld = split_pipe(line);
        if (fld.size() < 2) continue;
        if (fld[0] == "P" && fld.size() >= 9) {
            PairRecord r{};
            r.pair_id   = std::strtoull(fld[1].c_str(), nullptr, 10);
            r.ticket_a  = std::strtoull(fld[2].c_str(), nullptr, 10);
            r.venue_a   = static_cast<std::uint32_t>(
                std::strtoul(fld[3].c_str(), nullptr, 10));
            r.ticket_b  = std::strtoull(fld[4].c_str(), nullptr, 10);
            r.venue_b   = static_cast<std::uint32_t>(
                std::strtoul(fld[5].c_str(), nullptr, 10));
            r.entry_gap = std::strtoll(fld[6].c_str(), nullptr, 10);
            r.pair_kind = std::atoi(fld[7].c_str());
            r.ts_ns     = std::strtoll(fld[8].c_str(), nullptr, 10);
            open[r.pair_id] = r;
        } else if (fld[0] == "PC") {
            open.erase(std::strtoull(fld[1].c_str(), nullptr, 10));
        }
    }
    for (const auto& [id, r] : open) {
        (void)id;
        out.push_back(r);
    }
    return out;
}

std::vector<JournalRecord> PositionJournal::load() const {
    std::vector<JournalRecord> out;
    if (path_.empty()) return out;
    std::ifstream f(path_);
    if (!f) return out;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        std::vector<std::string> fld;
        std::size_t start = 0;
        while (true) {
            const std::size_t bar = line.find('|', start);
            if (bar == std::string::npos) {
                fld.push_back(line.substr(start));
                break;
            }
            fld.push_back(line.substr(start, bar - start));
            start = bar + 1;
        }
        if (fld.size() < 4) continue; // torn line
        JournalRecord r{};
        r.symbol = fld[1];
        if (fld[0] == "O" && fld.size() >= 7) {
            r.kind = JournalKind::Open;
            r.ticket = std::strtoull(fld[2].c_str(), nullptr, 10);
            r.side = fld[3] == "B" ? Side::Buy : Side::Sell;
            r.lots = std::strtoll(fld[4].c_str(), nullptr, 10);
            r.price = std::strtoll(fld[5].c_str(), nullptr, 10);
            r.ts_ns = std::strtoll(fld[6].c_str(), nullptr, 10);
            if (fld.size() >= 8)
                r.signal_px = std::strtoll(fld[7].c_str(), nullptr, 10);
            out.push_back(std::move(r));
        } else if (fld[0] == "C" && fld.size() >= 4) {
            r.kind = JournalKind::Close;
            r.ticket = std::strtoull(fld[2].c_str(), nullptr, 10);
            r.ts_ns = std::strtoll(fld[3].c_str(), nullptr, 10);
            out.push_back(std::move(r));
        }
    }
    return out;
}

std::map<std::uint64_t, JournalRecord> PositionJournal::open_tickets() const {
    std::map<std::uint64_t, JournalRecord> open;
    for (const auto& r : load()) {
        if (r.kind == JournalKind::Open)
            open[r.ticket] = r;
        else
            open.erase(r.ticket); // closed
    }
    return open;
}

bool OrderJournal::append_send(std::uint64_t id, const std::string& symbol,
                               Side side, Lots lots, Px price,
                               std::uint32_t venue, Nanos ts) {
    std::string line = "S|";
    line += std::to_string(id);
    line += '|';
    line += symbol;
    line += side == Side::Buy ? "|B|" : "|S|";
    line += std::to_string(lots);
    line += '|';
    line += std::to_string(price);
    line += '|';
    line += std::to_string(venue);
    line += '|';
    line += std::to_string(ts);
    return append_line(path_, line);
}

bool OrderJournal::append_report(std::uint64_t id, const char* status, Lots qty,
                                 Px px, std::uint64_t ticket, Nanos ts) {
    std::string line = "R|";
    line += std::to_string(id);
    line += '|';
    line += status != nullptr ? status : "?";
    line += '|';
    line += std::to_string(qty);
    line += '|';
    line += std::to_string(px);
    line += '|';
    line += std::to_string(ticket);
    line += '|';
    line += std::to_string(ts);
    return append_line(path_, line);
}

std::size_t OrderJournal::lines() const {
    if (path_.empty()) return 0;
    std::ifstream f(path_);
    if (!f) return 0;
    std::size_t n = 0;
    std::string line;
    while (std::getline(f, line)) ++n;
    return n;
}

BookReconcileResult reconcile_book(
    const TerminalSnapshot& snapshot,
    const BookReconcileContext& context,
    const std::vector<BookEntry>& book) {
    BookReconcileResult result{};
    if (!snapshot.complete || snapshot.symbol.empty() ||
        !context.symbol_known || context.orders_moving ||
        context.book_busy)
        return result;
    result.complete = true;

    std::map<std::uint64_t, const BookEntry*> expected;
    for (const auto& entry : book) {
        if (entry.ticket == 0) continue;
        if (expected.count(entry.ticket) == 0)
            expected.emplace(entry.ticket, &entry);
    }
    std::map<std::uint64_t, const TerminalTicket*> actual;
    for (const auto& ticket : snapshot.tickets) {
        if (ticket.ticket == 0) continue;
        actual[ticket.ticket] = &ticket;
    }

    for (const auto& [ticket, entry] : expected) {
        const auto it = actual.find(ticket);
        if (it == actual.end()) {
            BookIssue issue{};
            issue.kind          = BookIssueKind::Missing;
            issue.ticket        = ticket;
            issue.engine        = entry->engine;
            issue.expected_lots = entry->lots;
            issue.expected_side = entry->side;
            result.issues.push_back(std::move(issue));
            result.stale.push_back(ticket);
            continue;
        }
        result.matched.push_back(ticket);
        const TerminalTicket& broker = *it->second;
        if (broker.lots != entry->lots) {
            BookIssue issue{};
            issue.kind          = BookIssueKind::Volume;
            issue.ticket        = ticket;
            issue.engine        = entry->engine;
            issue.expected_lots = entry->lots;
            issue.actual_lots   = broker.lots;
            issue.expected_side = entry->side;
            issue.actual_type   = broker.type;
            result.issues.push_back(std::move(issue));
        }
        const Side broker_side =
            broker.type == 0 ? Side::Buy : Side::Sell;
        if (entry->has_side && entry->side != broker_side) {
            BookIssue issue{};
            issue.kind          = BookIssueKind::Side;
            issue.ticket        = ticket;
            issue.engine        = entry->engine;
            issue.expected_lots = entry->lots;
            issue.actual_lots   = broker.lots;
            issue.expected_side = entry->side;
            issue.actual_type   = broker.type;
            result.issues.push_back(std::move(issue));
        }
    }
    for (const auto& [ticket, broker] : actual) {
        (void)ticket;
        if (expected.count(broker->ticket) != 0) continue;
        BookIssue issue{};
        issue.kind        = BookIssueKind::Unknown;
        issue.ticket      = broker->ticket;
        issue.actual_lots = broker->lots;
        issue.actual_type = broker->type;
        result.issues.push_back(std::move(issue));
        result.unknown.push_back(*broker);
    }
    result.mismatch = !result.issues.empty();
    return result;
}

EmergencyResetPlan plan_emergency_reset(
    const TerminalSnapshot& snapshot,
    const std::vector<BookEntry>& book,
    Nanos now, Nanos hold_ns) {
    EmergencyResetPlan plan{};
    BookReconcileContext context{};
    context.symbol_known = true;
    const BookReconcileResult compare =
        reconcile_book(snapshot, context, book);
    if (!compare.complete || !compare.mismatch)
        return plan;
    plan.active = true;
    plan.stale_local = compare.stale;

    std::map<std::uint64_t, const TerminalTicket*> actual;
    for (const auto& ticket : snapshot.tickets)
        if (ticket.ticket != 0) actual[ticket.ticket] = &ticket;

    std::map<std::uint64_t, bool> close_seen;
    for (const auto& entry : book) {
        if (entry.ticket == 0 || close_seen.count(entry.ticket) != 0)
            continue;
        const auto it = actual.find(entry.ticket);
        if (it == actual.end() || it->second->lots <= 0) continue;
        close_seen[entry.ticket] = true;
        BookEntry close = entry;
        close.lots = it->second->lots; // broker truth
        plan.close_known.push_back(std::move(close));
    }
    for (const auto& ticket : compare.unknown)
        if (ticket.lots > 0)
            plan.close_unknown.push_back(ticket);
    plan.resume_ns = now + (hold_ns > 0 ? hold_ns : 0);
    return plan;
}

RecoveryPlan build_recovery_plan(
    const std::map<std::uint64_t, JournalRecord>& journal_open,
    const TerminalSnapshot& terminal,
    const std::vector<PairRecord>& pairs) {
    RecoveryPlan plan{};
    // Snapshot rows are keyed by ticket: a duplicated ticket must not produce
    // two plan entries (double bookkeeping after restart). Last row wins, the
    // same rule reconcile_book() applies to its AUDIT snapshot. Ticket 0 is
    // never actionable and is ignored, as in reconcile_book().
    std::map<std::uint64_t, TerminalTicket> terminal_by_ticket;
    for (const auto& t : terminal.tickets)
        if (t.ticket != 0) terminal_by_ticket[t.ticket] = t;
    for (const auto& [ticket, t] : terminal_by_ticket) {
        if (journal_open.count(ticket) != 0)
            plan.adopt.push_back(t);
        else
            plan.close_unknown.push_back(t);
    }
    for (const auto& [ticket, rec] : journal_open) {
        (void)rec;
        if (terminal_by_ticket.count(ticket) == 0)
            plan.drop_stale.push_back(rec);
    }
    for (const auto& p : pairs) {
        bool a = false;
        bool b = false;
        for (const auto& t : plan.adopt) {
            if (t.ticket == p.ticket_a) a = true;
            if (t.ticket == p.ticket_b) b = true;
        }
        if (a && b)
            plan.adopt_pairs.push_back(p);
        else
            plan.drop_pairs.push_back(p); // split/stale: operator must flatten
    }
    return plan;
}

} // namespace hft
