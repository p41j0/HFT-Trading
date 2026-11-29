#pragma once
// S2 Provider Registry: one spec per logical market-data/execution provider.
//
// A provider is not the same thing as a global venue integer. The registry
// assigns each venue a role (FAST/SIGNAL/SLOW/BACKTEST), carries the connector,
// symbol-map and execution-policy metadata used by the workstation, and owns a
// stable handle with quote state. Strategies and engines store handles; the
// numeric venue id remains only the wire/routing key.
//
// Start validation is fail-closed: no new entry may fire until every live
// provider (FAST, SIGNAL, SLOW) has delivered at least one valid quote.
// BACKTEST providers are metadata-only and never gate live entries.
//
// The registry is owned by the trading thread after construction. Handles are
// stable because providers live in unique_ptr slots; observe() is allocation
// free after the first quote for each (provider, symbol) pair.
#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hft {

enum class ProviderRole : std::uint8_t {
    Fast = 0,
    Signal,
    Slow,
    Backtest
};

constexpr std::size_t kProviderRoleCount = 4;

const char* provider_role_name(ProviderRole role) noexcept;
bool parse_provider_role(std::string_view text, ProviderRole& out) noexcept;

struct ProviderSpec {
    ProviderRole role = ProviderRole::Fast;
    std::uint32_t venue_id = 0;
    std::string name;
    std::string connector_type;
    std::string symbol_map;
    std::string exec_policy;
    // Empty = provider serves every configured strategy symbol. A non-empty
    // list is checked on Start so a provider cannot silently be counted as
    // quoted for a symbol it does not carry.
    std::vector<std::string> symbols;

    bool live() const noexcept { return role != ProviderRole::Backtest; }
    bool serves(std::string_view symbol) const noexcept;
};

struct ProviderQuote {
    std::string symbol;
    Nanos       first_ns = 0;
    Nanos       last_ns  = 0;
    std::uint64_t count  = 0;
    Px          bid      = 0;
    Px          ask      = 0;
};

// Stable provider handle. SymbolEngine stores `const Provider*`, never a copy
// of mutable quote state, so role/metadata cannot drift mid-session.
class Provider final {
public:
    const ProviderSpec& spec() const noexcept { return spec_; }
    std::uint32_t venue_id() const noexcept { return spec_.venue_id; }
    ProviderRole role() const noexcept { return spec_.role; }
    const char* role_name() const noexcept {
        return provider_role_name(spec_.role);
    }
    bool live() const noexcept { return spec_.live(); }
    bool serves(std::string_view symbol) const noexcept {
        return spec_.serves(symbol);
    }

    bool quoted() const noexcept { return quote_count_ != 0; }
    bool quoted_for(std::string_view symbol) const noexcept;
    bool fresh_for(std::string_view symbol, Nanos now,
                   Nanos max_age_ns) const noexcept;
    const ProviderQuote* quote_for(std::string_view symbol) const noexcept;

    Nanos first_quote_ns() const noexcept { return first_quote_ns_; }
    Nanos last_quote_ns() const noexcept { return last_quote_ns_; }
    std::uint64_t quote_count() const noexcept { return quote_count_; }
    const std::vector<ProviderQuote>& quotes() const noexcept {
        return quotes_;
    }

private:
    friend class ProviderRegistry;
    explicit Provider(ProviderSpec spec) : spec_(std::move(spec)) {}
    void observe(const TickData& tick) noexcept;
    void observe(std::string_view symbol, Nanos receive_ns, Px bid,
                 Px ask) noexcept;

    ProviderSpec               spec_{};
    std::vector<ProviderQuote> quotes_;
    Nanos                      first_quote_ns_ = 0;
    Nanos                      last_quote_ns_  = 0;
    std::uint64_t              quote_count_    = 0;
};

using ProviderHandle = Provider;

class ProviderRegistry final {
public:
    ProviderRegistry() = default;
    ProviderRegistry(const ProviderRegistry&) = delete;
    ProviderRegistry& operator=(const ProviderRegistry&) = delete;

    // Adds one provider. Duplicate venue ids are errors; a same-id/same-role
    // duplicate returns the existing stable handle.
    Provider* add(const ProviderSpec& spec, std::string* error = nullptr);

    Provider* find(std::uint32_t venue_id) noexcept;
    const Provider* find(std::uint32_t venue_id) const noexcept;

    // Updates the handle for a tick's venue. Returns false for a venue that
    // is not registered (the strategy ring still sees the tick; Start and
    // diagnostics deliberately do not count it).
    bool observe(const TickData& tick) noexcept;
    bool observe(std::uint32_t venue_id, const char* symbol,
                 Nanos receive_ns, Px bid, Px ask) noexcept;

    bool all_quoted(std::string* missing = nullptr) const;
    std::size_t live_count() const noexcept;
    std::size_t quoted_live_count() const noexcept;
    std::size_t count_role(ProviderRole role) const noexcept;
    std::vector<Provider*> by_role(ProviderRole role);
    std::vector<const Provider*> by_role(ProviderRole role) const;
    std::vector<std::uint32_t> venue_ids(ProviderRole role) const;
    const std::vector<std::unique_ptr<Provider>>& entries() const noexcept {
        return providers_;
    }
    std::size_t size() const noexcept { return providers_.size(); }
    void clear() noexcept { providers_.clear(); }

private:
    std::vector<std::unique_ptr<Provider>> providers_;
};

// S2 build inputs are the venues the running configuration can actually feed
// and execute. `live` is auto-registered; an explicit `providers` config key may
// declare role/metadata or extra providers, but cannot point a FAST/SIGNAL id
// at a venue with no feed, cannot contradict an auto role, and must still cover
// every configured execution venue.
struct ProviderBuildInput {
    std::vector<std::uint32_t> fast;
    std::vector<std::uint32_t> signal;
    std::vector<std::uint32_t> slow;
    std::vector<std::uint32_t> feed_venues;
    std::vector<std::uint32_t> execution_venues;
    std::vector<std::string>   symbols;
};

// Builds from AppConfig.raw. Returns false with a precise config error on a
// malformed `providers` list, role conflict, missing feed/execution route,
// unknown symbol, or role-count violation.
bool build_provider_registry(const struct AppConfig& cfg,
                             const ProviderBuildInput& input,
                             ProviderRegistry& out,
                             std::string* error = nullptr);

// Human/default metadata helpers (exposed for check-config and tests).
std::string provider_default_connector(const struct AppConfig& cfg,
                                       ProviderRole role,
                                       std::uint32_t venue_id);
std::string provider_default_name(const struct AppConfig& cfg,
                                  ProviderRole role,
                                  std::uint32_t venue_id);

} // namespace hft
