#pragma once
// Crash-recovery primitives shared by the live engine and the unit tests.
//
// OrderReaper - deadline state machine for EA orders. The EA reports each
// command exactly once, but a REPORT can be lost (socket reset right after
// OrderSendAsync, terminal restart, ...). Every sent order is armed here:
//     sent --(order_timeout)--> Probe --(probe_grace)--> AssumeNoFill
// Probe asks the EA for a full position-ticket snapshot ("AUDIT|<sym>" wire
// command); AssumeNoFill clears the local in-flight gate so the engine can
// never wedge forever. The snapshot drives reconciliation (below).
//
// PositionJournal - append-only flat text, pipe-delimited records:
//     O|SYM|ticket|B|S|lots|price|ts_ns     (entry fill)
//     C|SYM|ticket|ts_ns                   (confirmed close fill)
// load() is crash-tolerant (a torn trailing line is ignored). open_tickets()
// yields the engine's own book as last persisted.
//
// Reconciler - compares journal open tickets with the terminal snapshot and
// yields the safe plan in RecoveryPlan:
//   adopt         - journal AND terminal (restore engine bookkeeping)
//   close_unknown - terminal only (REPORT lost: close from the engine side)
//   drop_stale    - journal only (closed externally: forget it)
// The engine refuses new entries until the plan has been applied.
#include "types.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hft {

// --- order reaper -----------------------------------------------------------
enum class ReapAction : std::uint8_t { None = 0, Probe, AssumeNoFill };

struct ReapEvent {
    std::uint64_t order_id = 0;
    ReapAction    action   = ReapAction::None;
    char          symbol[12] = {};
};

class OrderReaper {
public:
    Nanos order_timeout_ns = 5000000000LL; // 5 s: REPORT deadline
    Nanos probe_grace_ns   = 3000000000LL; // 3 s: AUDIT answer window

    void arm(std::uint64_t id, Nanos now, const char* symbol) {
        Pending p{};
        p.armed_ns = now;
        p.stage    = 0;
        std::snprintf(p.symbol, sizeof(p.symbol), "%s",
                      symbol != nullptr ? symbol : "");
        pending_[id] = p;
    }
    void disarm(std::uint64_t id) { pending_.erase(id); }
    void clear() noexcept { pending_.clear(); }
    bool armed(std::uint64_t id) const { return pending_.count(id) != 0; }
    std::size_t size() const noexcept { return pending_.size(); }

    // Returns the actions this order crossed since the previous call.
    std::vector<ReapEvent> tick(Nanos now) {
        std::vector<ReapEvent> out;
        for (auto it = pending_.begin(); it != pending_.end();) {
            Pending& p = it->second;
            ReapEvent ev{};
            ev.order_id = it->first;
            std::snprintf(ev.symbol, sizeof(ev.symbol), "%s", p.symbol);
            if (p.stage == 0 && now - p.armed_ns >= order_timeout_ns) {
                p.stage    = 1;
                p.stage_ns = now;
                ev.action  = ReapAction::Probe;
                out.push_back(ev);
                ++it;
            } else if (p.stage == 1 && now - p.stage_ns >= probe_grace_ns) {
                ev.action = ReapAction::AssumeNoFill;
                out.push_back(ev);
                it = pending_.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }

private:
    struct Pending {
        Nanos armed_ns = 0;
        Nanos stage_ns = 0;
        int   stage    = 0;
        char  symbol[12] = {};
    };
    std::unordered_map<std::uint64_t, Pending> pending_;
};

// --- position journal --------------------------------------------------------
enum class JournalKind : char { Open = 'O', Close = 'C' };

struct JournalRecord {
    JournalKind   kind   = JournalKind::Open;
    std::string   symbol;
    std::uint64_t ticket = 0;
    Side          side   = Side::Buy;
    Lots          lots   = 0;
    Px            price  = 0;
    Nanos         ts_ns  = 0;
    // A3: signal reference price at entry, for the TP/SL anchor = signal.
    // 0 on older journal lines (they simply anchor on the entry fill).
    Px            signal_px = 0;
};

// R-01: one TwoLeg hedge pair, journaled as a unit so a restart can restore
// the locked entry gap instead of adopting two unrelated positions.
struct PairRecord {
    std::uint64_t pair_id  = 0; // primary order id at entry
    std::uint64_t ticket_a = 0;
    std::uint32_t venue_a  = 0;
    std::uint64_t ticket_b = 0;
    std::uint32_t venue_b  = 0;
    Px            entry_gap = 0ull;
    int           pair_kind = 0; // 0 = long A, 1 = long B
    Nanos         ts_ns     = 0;
};

class PositionJournal {
public:
    explicit PositionJournal(std::string path) : path_(std::move(path)) {}
    bool enabled() const noexcept { return !path_.empty(); }
    const std::string& path() const noexcept { return path_; }

    bool append_open(const std::string& symbol, std::uint64_t ticket, Side side,
                     Lots lots, Px price, Nanos ts, Px signal_px = 0);
    bool append_close(const std::string& symbol, std::uint64_t ticket, Nanos ts);
    // Pair lifecycle (P| / PC| records, same append-only file).
    bool append_pair(const PairRecord& pair);
    bool append_pair_close(std::uint64_t pair_id, Nanos ts);
    std::vector<PairRecord> open_pairs() const;

    // Parses every complete record; a torn trailing line is ignored.
    std::vector<JournalRecord> load() const;

    // Open tickets implied by the journal (O without later C), last wins.
    std::map<std::uint64_t, JournalRecord> open_tickets() const;

private:
    std::string path_;
};

// Order lifecycle journal (S/R pipe records) for crash forensics.
class OrderJournal {
public:
    explicit OrderJournal(std::string path) : path_(std::move(path)) {}
    bool enabled() const noexcept { return !path_.empty(); }
    bool append_send(std::uint64_t id, const std::string& symbol, Side side,
                     Lots lots, Px price, std::uint32_t venue, Nanos ts);
    bool append_report(std::uint64_t id, const char* status, Lots qty, Px px,
                       std::uint64_t ticket, Nanos ts);
    // R-09: child-order plan bookkeeping. A plan is never resumed after a
    // restart; the records tell the operator that a parent plan was cut.
    bool append_algo_plan(const std::string& engine, const std::string& kind,
                          Lots total, int slices, int interval_ms, Nanos ts);
    bool append_algo_done(const std::string& engine, const char* reason,
                          Nanos ts);
    // C: cross-venue ML gate decision (append-only "G|" record). Parsers ignore
    // unknown types, so this never affects recovery. kind/gap are logs only.
    bool append_ml_gate(const std::string& engine, bool allow, int kind,
                        double gap_points, Nanos ts);
    std::vector<std::string> open_algo_plans() const;
    // R-05: ids with S| but no terminal R|/X| record (may still rest at venue).
    std::vector<std::uint64_t> pending_order_ids() const;
    std::size_t lines() const;
private:
    std::string path_;
};

// --- reconciliation ----------------------------------------------------------
struct TerminalTicket {
    std::uint64_t ticket = 0;
    int           type   = 0; // MT5 POSITION_TYPE: 0=buy, 1=sell
    Lots          lots   = 0;
    Px            price  = 0;
    std::uint32_t venue_id = 0; // executor venue that reported this ticket
};

struct TerminalSnapshot {
    std::uint32_t                venue_id = 0;
    std::string                  symbol;
    std::vector<TerminalTicket> tickets;
    bool                        complete = false;
    Nanos                       ts_ns    = 0;
};

// S7 live book: the report-driven book is compared with a complete terminal
// AUDIT snapshot. Unlike the startup plan below, here the broker is truth and
// every difference is a reason to flatten and pause, not to adopt.
struct BookEntry {
    std::uint64_t ticket = 0;
    Lots          lots   = 0;
    Side          side   = Side::Buy;
    bool          has_side = false;
    std::string   engine;
};

enum class BookIssueKind : std::uint8_t {
    Missing = 0, // book ticket absent at the broker
    Volume  = 1, // same ticket, different lots
    Side    = 2, // same ticket, opposite direction
    Unknown = 3  // broker ticket absent from the book
};

struct BookIssue {
    BookIssueKind kind         = BookIssueKind::Missing;
    std::uint64_t ticket       = 0;
    std::string   engine;
    Lots          expected_lots = 0;
    Lots          actual_lots   = 0;
    Side          expected_side = Side::Buy;
    int           actual_type   = 0;
};

struct BookReconcileContext {
    bool symbol_known = false;
    bool orders_moving = false;
    bool book_busy = false;
};

struct BookReconcileResult {
    bool complete = false; // snapshot passed every safety gate
    bool mismatch = false;
    std::vector<BookIssue>      issues;  // every difference found
    std::vector<std::uint64_t>  matched; // ticket on both sides
    std::vector<std::uint64_t>  stale;   // book-only ticket
    std::vector<TerminalTicket> unknown; // broker-only ticket
};

BookReconcileResult reconcile_book(const TerminalSnapshot& snapshot,
                                  const BookReconcileContext& context,
                                  const std::vector<BookEntry>& book);

struct EmergencyResetPlan {
    // active=false means the snapshot was not safe to act on.
    bool active = false;
    std::vector<BookEntry>      close_known;
    std::vector<TerminalTicket> close_unknown;
    std::vector<std::uint64_t>  stale_local;
    Nanos resume_ns = 0;
};

EmergencyResetPlan plan_emergency_reset(const TerminalSnapshot& snapshot,
                                        const std::vector<BookEntry>& book,
                                        Nanos now, Nanos hold_ns);

struct RecoveryPlan {
    std::vector<TerminalTicket> adopt;
    std::vector<TerminalTicket> close_unknown;
    std::vector<JournalRecord>  drop_stale;
    // R-01: both legs adopted -> pair state may be restored; otherwise the
    // pair record is stale/split and must be surfaced to the operator.
    std::vector<PairRecord>     adopt_pairs;
    std::vector<PairRecord>     drop_pairs;
    bool flat() const noexcept {
        return adopt.empty() && close_unknown.empty();
    }
};

RecoveryPlan build_recovery_plan(
    const std::map<std::uint64_t, JournalRecord>& journal_open,
    const TerminalSnapshot& terminal,
    const std::vector<PairRecord>& pairs = {});

} // namespace hft
