#include "hft/position.hpp"

#include <algorithm>
#include <cstring>

namespace hft {

PositionKeeper::PositionKeeper(double contract_size, Nanos pending_ttl_ns)
    : contract_(contract_size), pending_ttl_(pending_ttl_ns) {}

void PositionKeeper::register_order(std::uint64_t client_order_id, bool is_exit,
                                    Side side, Lots lots, Px ref_price) {
    Pending p;
    p.is_exit   = is_exit;
    p.side      = side;
    p.lots      = lots;
    p.ref_price = ref_price;
    p.ts        = now_ns();
    pending_[client_order_id] = p;
}

void PositionKeeper::apply_fill(std::uint64_t /*id*/, Side side, Lots fill_micro,
                                Px fill_price, bool is_exit, Px ref_price) {
    if (fill_micro <= 0) return;
    ++fills_;

    const Px   px       = fill_price > 0 ? fill_price : ref_price;
    const Lots before    = net_lots_;
    const Lots signed_f  = side == Side::Buy ? fill_micro : -fill_micro;
    const Lots after     = before + signed_f;          // EXACT
    const bool reducing  = before != 0 && (signed_f * before) < 0;

    if (!reducing) {
        // opening or adding in the same direction (weighted average entry)
        if (before == 0) {
            avg_entry_ = px;
            side_      = side;
            cycle_lots_ = fill_micro;
        } else {
            const Lots old_abs = before < 0 ? -before : before;
            // weighted average in Px: keeps the exact 1e-8 grid
            avg_entry_ = (avg_entry_ * old_abs + px * fill_micro) /
                         (old_abs + fill_micro);
            cycle_lots_ += fill_micro;
        }
        net_lots_ = after;
    } else {
        // reducing (close or reverse): book P&L on the closed portion.
        // EXACT integer price difference; single division into dollars.
        const Lots closed = std::min(fill_micro, before < 0 ? -before : before);
        const Px   diff   = side_ == Side::Buy ? px - avg_entry_
                                               : avg_entry_ - px;
        realized_pnl_ += static_cast<double>(diff * closed) *
                         (contract_ * 1e-10);
        if (point_px_ > 0 && cycle_lots_ > 0)
            realized_points_ +=
                static_cast<double>(diff) /
                static_cast<double>(point_px_) *
                (static_cast<double>(closed) /
                 static_cast<double>(cycle_lots_));
        net_lots_ = after;
        if (net_lots_ == 0) {
            avg_entry_ = 0;
            cycle_lots_ = 0;
        } else if ((net_lots_ > 0) != (before > 0)) {
            // position flipped: the remainder opens at this fill's price
            avg_entry_ = px;
            side_      = side;
            cycle_lots_ = net_lots_ > 0 ? net_lots_ : -net_lots_;
        }
    }
    (void)is_exit;
}

void PositionKeeper::prune(Nanos now) {
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (now - it->second.ts > pending_ttl_)
            it = pending_.erase(it);
        else
            ++it;
    }
}

bool PositionKeeper::busy(Nanos now) {
    prune(now);
    return !pending_.empty();
}

void PositionKeeper::on_report(const ExecutionReport& rep) {
    const auto it = pending_.find(rep.client_order_id);

    if (std::strcmp(rep.status, "REJECTED") == 0) {
        ++rejects_;
        if (it != pending_.end()) pending_.erase(it);
        return;
    }

    const bool terminal_fill = std::strcmp(rep.status, "FILLED") == 0;
    const bool partial_fill  = std::strcmp(rep.status, "PARTIAL_FILL") == 0;
    if (!terminal_fill && !partial_fill)
        return; // NEW / ACCEPTED / INFO: awaiting fills, keep pending

    // incremental delta contributed by this report (EXACT micro-lots)
    Lots delta = rep.filled_qty;
    if (rep.cumulative) {
        const Lots prev = applied_[rep.client_order_id];
        delta = rep.filled_qty - prev;
        if (delta < 0) delta = 0;
        applied_[rep.client_order_id] = rep.filled_qty;
    } else {
        applied_[rep.client_order_id] += rep.filled_qty;
    }

    if (it == pending_.end()) {
        // fills must match a registered order; ignore strays so no phantom
        // position can appear from a venue-initiated event
        ++unmatched_;
        return;
    }

    apply_fill(rep.client_order_id, it->second.side, delta, rep.avg_price,
               it->second.is_exit, it->second.ref_price);

    // terminal: explicit FILLED, or cumulative reached the registered size
    // (FIX partial-fill stream carries increasing CumQty)
    if (terminal_fill ||
        (rep.cumulative && rep.filled_qty + 1 >= it->second.lots))
        pending_.erase(it);
}

} // namespace hft
