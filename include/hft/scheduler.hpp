#pragma once
// Strategy scheduler (plan §2 Phase 2: "multi-strategy container with
// priority scheduling"):
//   - ROUTE: each inbound tick is dispatched to the engine that owns its
//     symbol (O(1) hash map).
//   - PRIORITIZE: signal draining iterates engines in priority order
//     (lower number = higher priority); engines sharing a priority are
//     visited round-robin so no tier starves.
// Header-only; engines are registered with raw IStrategy pointers owned
// elsewhere (main's SymbolEngine structs).
#include "market_data.hpp"
#include "strategy.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace hft {

class StrategyScheduler {
public:
    // priority: lower number drains first; ties round-robin.
    void add(const std::string& symbol, IStrategy* strat, int priority) {
        engines_.push_back({symbol, strat, priority, 0});
        by_symbol_.insert({symbol, strat}); // multi-map: A/B share a symbol
        std::stable_sort(engines_.begin(), engines_.end(),
                         [](const Engine& a, const Engine& b) {
                             return a.priority < b.priority;
                         });
    }

    // Remove one registration of strat (live tab rebuild). Returns false when
    // the pointer was never registered; remaining engines keep their order.
    bool remove(IStrategy* strat) {
        if (strat == nullptr) return false;
        for (auto it = engines_.begin(); it != engines_.end(); ++it) {
            if (it->strat != strat) continue;
            const auto range = by_symbol_.equal_range(it->symbol);
            for (auto m = range.first; m != range.second; ++m) {
                if (m->second == strat) {
                    by_symbol_.erase(m);
                    break;
                }
            }
            engines_.erase(it);
            return true;
        }
        return false;
    }

    // Route a tick to the FIRST engine owning its symbol (nullptr if none).
    IStrategy* route(const TickData& tick) const {
        const auto it = by_symbol_.find(tick.symbol);
        return it == by_symbol_.end() ? nullptr : it->second;
    }

    // All engines for the symbol (A/B groups share one symbol).
    std::vector<IStrategy*> route_all(const TickData& tick) const {
        std::vector<IStrategy*> out;
        const auto range = by_symbol_.equal_range(tick.symbol);
        for (auto it = range.first; it != range.second; ++it)
            out.push_back(it->second);
        return out;
    }

    // Visit every engine in priority order; engines within one priority
    // tier rotate their start position each pass (round-robin fairness).
    template <typename F>
    void for_each_engine(F&& f) {
        std::size_t i = 0;
        while (i < engines_.size()) {
            // find the tier [i, j) sharing the same priority
            std::size_t j = i + 1;
            while (j < engines_.size() && engines_[j].priority == engines_[i].priority)
                ++j;
            const std::size_t tier = j - i;
            const std::size_t start = rr_ % tier;
            for (std::size_t k = 0; k < tier; ++k)
                f(*engines_[i + (start + k) % tier].strat);
            i = j;
        }
        ++rr_;
    }

    std::size_t size() const noexcept { return engines_.size(); }

private:
    struct Engine {
        std::string symbol;
        IStrategy*  strat;
        int         priority;
        std::uint64_t visits;
    };
    std::vector<Engine>                        engines_;
    std::unordered_multimap<std::string, IStrategy*> by_symbol_;
    std::uint64_t                              rr_ = 0;
};

} // namespace hft
