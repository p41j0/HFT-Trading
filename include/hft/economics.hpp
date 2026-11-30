#pragma once
// S14 per-venue economics: the same symbol can be quoted by several brokers
// with a different contract size (units per 1.00 lot) and a different quote
// point. Strategy points stay a strategy unit defined by the config `point`;
// they are never re-derived from broker digits. That distinction matters for
// 3-digit XAUUSD: 1 broker point = 0.001 price, while the strategy point may
// still be 0.01, so USD per strategy point is unchanged without inflating the
// contract size (inflating it would also inflate reported P&L).
#include "types.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>
#include <string_view>

namespace hft {

struct VenueEconomics {
    std::uint32_t venue_id       = 0;
    double        contract_size  = 0.0; // broker units per 1.00 lot
    double        strategy_point = 0.0; // config point: gap/TP/SL unit
    double        broker_point   = 0.0; // SPEC point; 0 until reported

    double usd_per_strategy_point() const noexcept {
        return contract_size * strategy_point;
    }
    double usd_per_broker_point() const noexcept {
        return contract_size * broker_point;
    }
    double broker_points_per_strategy_point() const noexcept {
        if (broker_point <= 0.0) return 0.0;
        return strategy_point / broker_point;
    }
};

inline double usd_per_point_per_lot(double contract_size,
                                    double point_size) noexcept {
    if (!std::isfinite(contract_size) || !std::isfinite(point_size))
        return 0.0;
    if (contract_size <= 0.0 || point_size <= 0.0) return 0.0;
    return contract_size * point_size;
}

// Exact P&L shape used by PositionKeeper, expressed for one position:
// dollars = price_move * lots * contract_size.
inline double usd_pnl_per_lots(double contract_size, double lots,
                               double price_move) noexcept {
    if (!std::isfinite(contract_size) || !std::isfinite(lots) ||
        !std::isfinite(price_move))
        return 0.0;
    return price_move * lots * contract_size;
}

// "2:100,3:100,4:100" -> venue id to contract size. Empty text is valid and
// means no overrides. Duplicates and zero/negative sizes fail closed.
inline bool parse_venue_contract_sizes(
    std::string_view text,
    std::map<std::uint32_t, double>* out,
    std::string* error = nullptr) {
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) *error = message;
        return false;
    };
    const auto trim = [](std::string_view value) {
        while (!value.empty() &&
               (value.front() == ' ' || value.front() == '\t'))
            value.remove_prefix(1);
        while (!value.empty() &&
               (value.back() == ' ' || value.back() == '\t'))
            value.remove_suffix(1);
        return value;
    };
    if (out == nullptr) return fail("output is null");
    out->clear();
    if (text.empty()) return true;

    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t comma = text.find(',', pos);
        std::string_view item = text.substr(
            pos, comma == std::string_view::npos
                     ? std::string_view::npos : comma - pos);
        pos = comma == std::string_view::npos
                  ? text.size() : comma + 1;
        item = trim(item);
        if (item.empty()) continue;

        const std::size_t colon = item.find(':');
        if (colon == std::string_view::npos)
            return fail("entry needs venue:contract");
        std::string_view venue_text = trim(item.substr(0, colon));
        std::string_view contract_text = trim(item.substr(colon + 1));
        if (venue_text.empty() || contract_text.empty())
            return fail("entry needs venue:contract");

        if (venue_text.size() > 10)
            return fail("venue id out of range");
        std::uint64_t venue = 0;
        for (const char ch : venue_text) {
            if (ch < '0' || ch > '9')
                return fail("venue id is not a number");
            venue = venue * 10 + static_cast<std::uint64_t>(ch - '0');
            if (venue > std::numeric_limits<std::uint32_t>::max())
                return fail("venue id out of range");
        }
        if (venue == 0) return fail("venue id must be > 0");

        const std::string value(contract_text);
        char* end = nullptr;
        const double contract = std::strtod(value.c_str(), &end);
        if (end != value.c_str() + value.size() ||
            !std::isfinite(contract) || contract <= 0.0 ||
            contract > 1.0e12)
            return fail("contract size must be > 0 and <= 1e12");

        const auto venue_id = static_cast<std::uint32_t>(venue);
        if (out->count(venue_id) != 0)
            return fail("venue id repeated");
        (*out)[venue_id] = contract;
    }
    return true;
}

inline double venue_contract_size(
    const std::map<std::uint32_t, double>& overrides,
    std::uint32_t venue_id, double symbol_default) noexcept {
    const auto it = overrides.find(venue_id);
    return it == overrides.end() ? symbol_default : it->second;
}

} // namespace hft
