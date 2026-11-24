#pragma once
// L2 order book with delta updates + microprice (roadmap #7).
//
// Fixed depth per side (default 10) is enough for top-of-book strategies while
// keeping the hot path allocation-free. Depth is a compile-time parameter so a
// strategy that needs a deeper view instantiates OrderBook<20> without paying
// for it in the default hot path. Updates are applied as deltas
// (New/Change/Delete), mirroring FIX MDUpdateAction 279; levels are sorted
// (bids descending, asks ascending) on insert.
#include "types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace hft {

struct DepthLevel {
    Px     price = 0;
    double size  = 0.0;
};

enum class MdUpdateAction : std::uint8_t { New = 0, Change = 1, Delete = 2 };

struct DepthUpdate {
    Side           side   = Side::Buy;
    MdUpdateAction action = MdUpdateAction::New;
    Px             price  = 0;
    double         size   = 0.0;
};

template <int Depth = 10>
class OrderBook {
    static_assert(Depth > 0, "order book depth must be positive");

public:
    static constexpr int kDepth = Depth;

    void clear() {
        nbid_ = 0;
        nask_ = 0;
        last_seq_ = 0;
        seq_gaps_ = 0;
    }

    int bid_levels() const noexcept { return nbid_; }
    int ask_levels() const noexcept { return nask_; }

    void apply(const DepthUpdate& u); // delta update, bounded at kDepth

    // Optional exchange/book sequence tracking: call with the incrementing
    // update sequence so a missed run is counted instead of silently merged.
    void note_sequence(std::uint64_t seq) noexcept {
        if (seq == 0) return;
        if (last_seq_ != 0 && seq != last_seq_ + 1) ++seq_gaps_;
        last_seq_ = seq;
    }
    std::uint64_t seq_gaps() const noexcept { return seq_gaps_; }

    bool best_bid(Px& px, double& sz) const {
        if (nbid_ == 0) return false;
        px = bids_[0].price;
        sz = bids_[0].size;
        return true;
    }
    bool best_ask(Px& px, double& sz) const {
        if (nask_ == 0) return false;
        px = asks_[0].price;
        sz = asks_[0].size;
        return true;
    }

    Px mid() const {
        if (nbid_ == 0 || nask_ == 0) return 0;
        return (bids_[0].price + asks_[0].price) / 2;
    }

    // Quantity-weighted top-of-book price: (bid*ask_sz + ask*bid_sz)/(bs+as).
    Px microprice() const {
        if (nbid_ == 0 || nask_ == 0) return 0;
        const double bs = bids_[0].size;
        const double as = asks_[0].size;
        if (bs + as <= 0.0) return mid();
        const double num = static_cast<double>(bids_[0].price) * as +
                           static_cast<double>(asks_[0].price) * bs;
        return static_cast<Px>(num / (bs + as));
    }

    // Top-of-book imbalance in [-1, 1]: positive = bid-heavy.
    double imbalance() const {
        if (nbid_ == 0 || nask_ == 0) return 0.0;
        const double b = bids_[0].size;
        const double a = asks_[0].size;
        if (a + b <= 0.0) return 0.0;
        return (b - a) / (b + a);
    }

    const DepthLevel* bids() const noexcept { return bids_.data(); }
    const DepthLevel* asks() const noexcept { return asks_.data(); }

private:
    void insert_level(bool buy, const DepthLevel& lvl);
    void erase_level(bool buy, Px price);

    std::array<DepthLevel, Depth> bids_{};
    std::array<DepthLevel, Depth> asks_{};
    int nbid_ = 0;
    int nask_ = 0;
    std::uint64_t last_seq_ = 0;
    std::uint64_t seq_gaps_ = 0;
};

template <int Depth>
inline void OrderBook<Depth>::insert_level(bool buy, const DepthLevel& lvl) {
    std::array<DepthLevel, Depth>& side = buy ? bids_ : asks_;
    int& n = buy ? nbid_ : nask_;
    if (lvl.size <= 0.0) return;
    if (n >= kDepth) {
        // book full: a worse-than-worst level is dropped, a better one
        // evicts the worst level (last slot, both sides sorted best-first)
        const bool beats_worst = buy ? (lvl.price > side[kDepth - 1].price)
                                : (lvl.price < side[kDepth - 1].price);
        if (!beats_worst) return;
        n = kDepth - 1;
    }
    int at = n;
    for (int i = 0; i < n; ++i) {
        const bool better = buy ? (side[i].price < lvl.price)
                                : (side[i].price > lvl.price);
        if (better) {
            at = i;
            break;
        }
    }
    for (int i = n; i > at; --i) side[i] = side[i - 1];
    side[at] = lvl;
    ++n;
}

template <int Depth>
inline void OrderBook<Depth>::erase_level(bool buy, Px price) {
    std::array<DepthLevel, Depth>& side = buy ? bids_ : asks_;
    int& n = buy ? nbid_ : nask_;
    for (int i = 0; i < n; ++i) {
        if (side[i].price == price) {
            for (int k = i; k + 1 < n; ++k) side[k] = side[k + 1];
            --n;
            return;
        }
    }
}

template <int Depth>
inline void OrderBook<Depth>::apply(const DepthUpdate& u) {
    if (u.price <= 0) return;
    if (u.action == MdUpdateAction::Delete) {
        erase_level(u.side == Side::Buy, u.price);
        return;
    }
    std::array<DepthLevel, Depth>& side =
        u.side == Side::Buy ? bids_ : asks_;
    const int n = u.side == Side::Buy ? nbid_ : nask_;
    for (int i = 0; i < n; ++i) {
        if (side[i].price == u.price) {
            if (u.action == MdUpdateAction::Delete) return;
            side[i].size = u.size; // change or refresh
            if (side[i].size <= 0.0) erase_level(u.side == Side::Buy, u.price);
            return;
        }
    }
    if (u.action == MdUpdateAction::New)
        insert_level(u.side == Side::Buy, DepthLevel{u.price, u.size});
}

} // namespace hft