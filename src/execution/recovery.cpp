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

} // namespace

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
    const TerminalSnapshot& terminal) {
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
    return plan;
}

} // namespace hft
