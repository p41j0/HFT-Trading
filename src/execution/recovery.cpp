#include "hft/recovery.hpp"

#include <system_error>

namespace hft {

namespace {

bool append_line(const std::string& path, const std::string& line) {
    if (path.empty()) return false;
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, ec); // ignore ec
    std::ofstream f(path, std::ios::app);
    if (!f) return false;
    f << line << '\n';
    f.flush();
    return static_cast<bool>(f);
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
                                  Px price, Nanos ts) {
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

RecoveryPlan build_recovery_plan(
    const std::map<std::uint64_t, JournalRecord>& journal_open,
    const TerminalSnapshot& terminal,
    const std::vector<PairRecord>& pairs) {
    RecoveryPlan plan{};
    std::map<std::uint64_t, bool> seen;
    for (const auto& t : terminal.tickets) {
        seen[t.ticket] = true;
        if (journal_open.count(t.ticket) != 0)
            plan.adopt.push_back(t);
        else
            plan.close_unknown.push_back(t);
    }
    for (const auto& [ticket, rec] : journal_open) {
        (void)rec;
        if (seen.count(ticket) == 0) plan.drop_stale.push_back(rec);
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
