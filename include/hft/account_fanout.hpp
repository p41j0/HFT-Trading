#pragma once
// Multi-account order fan-out (roadmap #11): every entry on the primary
// account is mirrored to follower accounts with an optional lot multiplier.
//
// Ticket mapping: MT5 accounts have independent position tickets, so a close
// request addresses the PRIMARY ticket; the fan-out looks up each follower's
// own ticket (learned from its entry report) and closes that. Accounts that
// never reported their entry are skipped loudly rather than opening an
// opposite position by accident.
//
// Reports from followers never reach the engine (they are internal copies);
// only the primary account's reports bubble up. Recovery AUDIT goes to every
// follower too, and any follower ticket the fan-out does not own is logged
// loudly for manual flattening (R-02: followers are never auto-adopted).
#include "execution.hpp"
#include "volume.hpp"

#include <cstdio>
#include <cstring>
#include <optional>

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace hft {

struct FanoutFollower {
    IOrderVenue* venue = nullptr;
    double       multiplier = 1.0;
};

class AccountFanout final : public IOrderVenue {
public:
    AccountFanout(IOrderVenue* primary, std::vector<FanoutFollower> followers)
        : primary_(primary), followers_(std::move(followers)) {}

    std::uint64_t send_order(const OrderRequest& req) override;
    std::optional<ExecutionReport> poll_report() override;
    bool cancel_order(std::uint64_t id) override;
    bool protect_position(std::uint32_t venue_id, std::uint64_t ticket,
                          Px sl_px, Px tp_px) override;
    // The bracket is placed on the primary only, so its outcome is the one
    // that matters. Without this forward the primary's ProtectResult queue
    // would fill up and the engine would never log a bracket rejection.
    bool take_protect_result(ProtectResult& out) override {
        return primary_->take_protect_result(out);
    }
    // Follower tickets are managed manually, so the symbol list that matters is
    // the primary's. Followers still get the request (request_symbol_list) so
    // their EaOrderVenue validates child lots against their own terminal.
    void request_symbol_list() override {
        for (auto& f : followers_) f.venue->request_symbol_list();
        primary_->request_symbol_list();
    }
    bool take_symbol_list(EaSymbolList& out) override {
        return primary_->take_symbol_list(out);
    }
    void request_audit(const char* symbol) override;
    bool take_audit(TerminalSnapshot& out) override;
    // S12: the primary owns sizing; followers still receive SPEC requests so
    // their own EaOrderVenue can validate the multiplied child lots. Their
    // spec events are drained (not returned) to keep queue memory bounded.
    void request_symbol_spec(const char* symbol) override;
    bool take_symbol_spec(SymbolSpec& out) override;
    bool query_symbol_spec(const char* symbol, SymbolSpec& out) const override {
        return primary_->query_symbol_spec(symbol, out);
    }

    std::uint64_t skipped_followers() const noexcept { return skipped_; }
    std::uint64_t follower_orphans() const noexcept { return follower_orphans_; }

private:
    void drain_followers();
    void learn_primary_ticket(std::uint64_t order_id, std::uint64_t ticket);

    struct FollowerOrder {
        std::size_t   idx = 0;
        std::uint64_t follower_id = 0;
        std::uint64_t primary_id = 0;
        Lots          lots = 0;
    };
    struct FollowerPos {
        std::uint64_t ticket = 0;
        Lots          lots = 0;
    };

    IOrderVenue* primary_;
    std::vector<FanoutFollower> followers_;
    std::map<std::uint64_t, std::uint64_t> primary_ticket_; // primary order -> ticket
    std::map<std::uint64_t, FollowerOrder> follower_orders_; // follower order id -> rec
    // primary position ticket -> (follower index -> follower position)
    std::map<std::uint64_t, std::map<std::size_t, FollowerPos>> tickets_;
    std::map<std::uint64_t, std::map<std::size_t, FollowerPos>> pending_pos_;
    std::uint64_t skipped_ = 0;
    std::uint64_t follower_orphans_ = 0;
};

inline std::uint64_t AccountFanout::send_order(const OrderRequest& req) {
    const std::uint64_t pid = primary_->send_order(req);
    if (pid == 0) return 0;
    if (req.position_id != 0) {
        // close: translate the primary ticket to each follower's own ticket
        const auto it = tickets_.find(req.position_id);
        for (std::size_t i = 0; i < followers_.size(); ++i) {
            if (it == tickets_.end() || it->second.count(i) == 0) {
                ++skipped_;
                continue; // unknown follower position: never guess
            }
            OrderRequest c = req;
            c.position_id = it->second[i].ticket;
            c.qty = it->second[i].lots;
            followers_[i].venue->send_order(c);
        }
        return pid;
    }
    for (std::size_t i = 0; i < followers_.size(); ++i) {
        OrderRequest c = req;
        const double scaled = static_cast<double>(req.qty) * followers_[i].multiplier;
        Lots lots = static_cast<Lots>(scaled < 1.0 ? 1.0 : scaled + 0.5);
        if (lots < 1) lots = 1;
        // S12: the follower terminal may have a coarser lot grid than the
        // primary. Size the mirror to the follower's real spec instead of
        // sending smoke the follower EA would reject.
        SymbolSpec fs{};
        if (followers_[i].venue->query_symbol_spec(req.symbol, fs) &&
            fs.valid()) {
            hft::VolumeSpec vspec{};
            vspec.fixed_lots = static_cast<double>(lots) /
                               static_cast<double>(LOT_SCALE);
            vspec.min_lots = static_cast<double>(fs.min_lots) /
                             static_cast<double>(LOT_SCALE);
            vspec.max_lots = static_cast<double>(fs.max_lots) /
                             static_cast<double>(LOT_SCALE);
            vspec.lot_step = static_cast<double>(fs.lot_step) /
                             static_cast<double>(LOT_SCALE);
            const Lots rounded = volume_from_lots(vspec.fixed_lots, vspec);
            if (rounded != lots) {
                std::printf("FANOUT follower %zu %s lots=%s -> %s "
                            "(broker grid %.2f/%.2f/%.2f)\n",
                            i + 1, req.symbol,
                            lots_to_string(lots).c_str(),
                            lots_to_string(rounded).c_str(),
                            vspec.min_lots, vspec.max_lots, vspec.lot_step);
                lots = rounded;
            }
        }
        c.qty = lots;
        c.position_id = 0;
        const auto fid = followers_[i].venue->send_order(c);
        if (fid != 0)
            follower_orders_[fid] = FollowerOrder{i, fid, pid, lots};
    }
    return pid;
}

inline void AccountFanout::learn_primary_ticket(std::uint64_t order_id,
                                                std::uint64_t ticket) {
    primary_ticket_[order_id] = ticket;
    const auto pending = pending_pos_.find(order_id);
    if (pending != pending_pos_.end()) {
        tickets_[ticket] = std::move(pending->second);
        pending_pos_.erase(pending);
    }
}

inline void AccountFanout::drain_followers() {
    for (std::size_t i = 0; i < followers_.size(); ++i) {
        while (auto rep = followers_[i].venue->poll_report()) {
            const auto fit = follower_orders_.find(rep->client_order_id);
            if (fit == follower_orders_.end()) continue;
            if (std::strcmp(rep->status, "FILLED") == 0 &&
                rep->position_id != 0) {
                const auto pit = primary_ticket_.find(fit->second.primary_id);
                if (pit != primary_ticket_.end()) {
                    tickets_[pit->second][i] = {rep->position_id, rep->filled_qty};
                } else {
                    pending_pos_[fit->second.primary_id][i] = {rep->position_id,
                                                               rep->filled_qty};
                }
            }
            if (std::strcmp(rep->status, "REJECTED") == 0 ||
                std::strcmp(rep->status, "FILLED") == 0)
                follower_orders_.erase(fit);
        }
    }
}

inline std::optional<ExecutionReport> AccountFanout::poll_report() {
    auto rep = primary_->poll_report();
    if (rep && std::strcmp(rep->status, "FILLED") == 0 &&
        rep->position_id != 0)
        learn_primary_ticket(rep->client_order_id, rep->position_id);
    drain_followers();
    if (rep) return rep;
    return std::nullopt;
}

inline bool AccountFanout::cancel_order(std::uint64_t id) {
    bool any = primary_->cancel_order(id);
    for (auto& f : followers_) {
        for (const auto& [fid, rec] : follower_orders_)
            if (rec.primary_id == id) any = f.venue->cancel_order(fid) || any;
    }
    return any;
}

// S8: the primary book carries the protective bracket. Follower tickets have
// their own broker-specific fills, so blindly copying the primary SL/TP price
// could place a stop on the wrong side of their entry; the operator's follower
// terminal keeps managing those manually.
inline bool AccountFanout::protect_position(std::uint32_t venue_id,
                                            std::uint64_t ticket,
                                            Px sl_px, Px tp_px) {
    return primary_->protect_position(venue_id, ticket, sl_px, tp_px);
}

inline void AccountFanout::request_audit(const char* symbol) {
    primary_->request_audit(symbol);
    // R-02: followers are not adopted, but their snapshots must be observed so
    // an unmanageable leftover position is reported instead of silently lost.
    for (auto& f : followers_)
        f.venue->request_audit(symbol);
}

inline void AccountFanout::request_symbol_spec(const char* symbol) {
    primary_->request_symbol_spec(symbol);
    for (auto& f : followers_)
        f.venue->request_symbol_spec(symbol);
}

inline bool AccountFanout::take_symbol_spec(SymbolSpec& out) {
    for (auto& f : followers_) {
        SymbolSpec ignored{};
        while (f.venue->take_symbol_spec(ignored)) {}
    }
    return primary_->take_symbol_spec(out);
}

inline bool AccountFanout::take_audit(TerminalSnapshot& out) {
    for (std::size_t i = 0; i < followers_.size(); ++i) {
        TerminalSnapshot fs{};
        if (!followers_[i].venue->take_audit(fs) || !fs.complete) continue;
        for (const auto& tt : fs.tickets) {
            bool known = false;
            for (const auto& [pid, m] : tickets_) {
                (void)pid;
                const auto it = m.find(i);
                if (it != m.end() && it->second.ticket == tt.ticket)
                    known = true;
            }
            for (const auto& [pid, m] : pending_pos_) {
                (void)pid;
                const auto it = m.find(i);
                if (it != m.end() && it->second.ticket == tt.ticket)
                    known = true;
            }
            if (!known) {
                ++follower_orphans_;
                std::printf("RECOVERY follower %zu orphan t=%llu %s lots=%lld "
                            "- close it manually (never adopted)\n",
                            i + 1, static_cast<unsigned long long>(tt.ticket),
                            fs.symbol.c_str(), static_cast<long long>(tt.lots));
            }
        }
    }
    return primary_->take_audit(out);
}

} // namespace hft