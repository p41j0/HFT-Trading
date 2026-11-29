#include "hft/provider_registry.hpp"

#include "hft/config.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace hft {
namespace {

std::string trim_copy(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end   = text.size();
    while (begin < end &&
           (text[begin] == ' ' || text[begin] == '\t' ||
            text[begin] == '\r' || text[begin] == '\n'))
        ++begin;
    while (end > begin &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' ||
            text[end - 1] == '\r' || text[end - 1] == '\n'))
        --end;
    return std::string(text.substr(begin, end - begin));
}

std::string lower_copy(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool equal_nocase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

bool same_symbol(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() &&
           (a.empty() || a == b);
}

bool parse_u32(std::string_view text, std::uint32_t& out) noexcept {
    const std::string value = trim_copy(text);
    if (value.empty()) return false;
    std::uint64_t parsed = 0;
    for (const char c : value) {
        if (c < '0' || c > '9') return false;
        parsed = parsed * 10ULL + static_cast<unsigned>(c - '0');
        if (parsed > 0xFFFFFFFFULL) return false;
    }
    if (parsed == 0) return false;
    out = static_cast<std::uint32_t>(parsed);
    return true;
}

bool contains_id(const std::vector<std::uint32_t>& ids,
                 std::uint32_t id) noexcept {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

bool valid_role(ProviderRole role) noexcept {
    switch (role) {
        case ProviderRole::Fast:
        case ProviderRole::Signal:
        case ProviderRole::Slow:
        case ProviderRole::Backtest:
            return true;
    }
    return false;
}

std::string metadata(const AppConfig& cfg, std::uint32_t venue_id,
                     std::string_view field,
                     const std::string& fallback) {
    return hft::lookup_str(
        cfg.raw,
        "provider." + std::to_string(venue_id) + "." + std::string(field),
        fallback);
}

bool make_spec(const AppConfig& cfg, ProviderRole role,
               std::uint32_t venue_id, const ProviderBuildInput& input,
               ProviderSpec& out, std::string* error) {
    out = ProviderSpec{};
    out.role     = role;
    out.venue_id = venue_id;

    out.name = metadata(cfg, venue_id, "name",
                        provider_default_name(cfg, role, venue_id));
    out.connector_type = metadata(
        cfg, venue_id, "connector",
        provider_default_connector(cfg, role, venue_id));
    out.symbol_map = metadata(cfg, venue_id, "symbol_map",
                              hft::lookup_str(cfg.raw, "symbol_map", ""));
    out.exec_policy = metadata(
        cfg, venue_id, "exec_policy",
        role == ProviderRole::Slow
            ? (cfg.order_venue.empty() ? "stub" : cfg.order_venue)
            : (role == ProviderRole::Backtest ? "backtest" : "reference"));

    if (!out.symbol_map.empty()) {
        for (const auto& pair : split_list(out.symbol_map)) {
            const std::size_t eq = pair.find('=');
            if (eq == std::string::npos || eq == 0 ||
                eq + 1 >= pair.size()) {
                if (error != nullptr)
                    *error = "provider " + std::to_string(venue_id) +
                             " symbol_map must be FROM=TO";
                return false;
            }
        }
    }

    const std::string symbols_override =
        metadata(cfg, venue_id, "symbols", "");
    if (symbols_override.empty()) {
        out.symbols = input.symbols;
        return true;
    }

    const auto listed = split_list(symbols_override);
    if (listed.empty()) {
        if (error != nullptr)
            *error = "provider " + std::to_string(venue_id) +
                     ".symbols is empty";
        return false;
    }

    bool wildcard = false;
    for (const auto& item : listed) {
        if (item == "*") {
            wildcard = true;
            if (listed.size() != 1) {
                if (error != nullptr)
                    *error = "provider " + std::to_string(venue_id) +
                             ".symbols wildcard must be alone";
                return false;
            }
            continue;
        }
        bool known = false;
        for (const auto& configured : input.symbols) {
            if (configured == item) {
                known = true;
                break;
            }
        }
        if (!known) {
            if (error != nullptr)
                *error = "provider " + std::to_string(venue_id) +
                         ".symbols has unknown symbol " + item;
            return false;
        }
        if (std::find(out.symbols.begin(), out.symbols.end(), item) ==
            out.symbols.end())
            out.symbols.push_back(item);
    }
    if (wildcard) out.symbols = input.symbols;
    if (out.symbols.empty()) {
        if (error != nullptr)
            *error = "provider " + std::to_string(venue_id) +
                     ".symbols is empty";
        return false;
    }
    return true;
}

} // namespace
const char* provider_role_name(ProviderRole role) noexcept {
    switch (role) {
        case ProviderRole::Fast: return "FAST";
        case ProviderRole::Signal: return "SIGNAL";
        case ProviderRole::Slow: return "SLOW";
        case ProviderRole::Backtest: return "BACKTEST";
    }
    return "?";
}

bool parse_provider_role(std::string_view text,
                         ProviderRole& out) noexcept {
    const std::string value = trim_copy(text);
    if (equal_nocase(value, "FAST")) {
        out = ProviderRole::Fast;
        return true;
    }
    if (equal_nocase(value, "SIGNAL")) {
        out = ProviderRole::Signal;
        return true;
    }
    if (equal_nocase(value, "SLOW")) {
        out = ProviderRole::Slow;
        return true;
    }
    if (equal_nocase(value, "BACKTEST")) {
        out = ProviderRole::Backtest;
        return true;
    }
    return false;
}

bool ProviderSpec::serves(std::string_view symbol) const noexcept {
    if (symbols.empty()) return true;
    for (const auto& served : symbols)
        if (same_symbol(served, symbol)) return true;
    return false;
}

bool Provider::quoted_for(std::string_view symbol) const noexcept {
    for (const auto& quote : quotes_) {
        if (same_symbol(quote.symbol, symbol) && quote.count != 0) return true;
    }
    return false;
}

bool Provider::fresh_for(std::string_view symbol, Nanos now,
                         Nanos max_age_ns) const noexcept {
    if (max_age_ns <= 0) return quoted_for(symbol);
    for (const auto& quote : quotes_) {
        if (!same_symbol(quote.symbol, symbol) || quote.count == 0) continue;
        if (now <= quote.last_ns) return true;
        return now - quote.last_ns <= max_age_ns;
    }
    return false;
}

const ProviderQuote* Provider::quote_for(
    std::string_view symbol) const noexcept {
    for (const auto& quote : quotes_)
        if (same_symbol(quote.symbol, symbol) && quote.count != 0)
            return &quote;
    return nullptr;
}

void Provider::observe(const TickData& tick) noexcept {
    std::size_t length = 0;
    while (length < sizeof(tick.symbol) && tick.symbol[length] != '\0')
        ++length;
    observe(std::string_view(tick.symbol, length), tick.receive_ts_ns,
            tick.bid, tick.ask);
}

void Provider::observe(std::string_view symbol, Nanos receive_ns,
                       Px bid, Px ask) noexcept {
    if (symbol.empty() || bid <= 0 || ask <= 0) return;
    if (!spec_.serves(symbol)) return;
    if (receive_ns <= 0) receive_ns = now_ns();

    ProviderQuote* slot = nullptr;
    for (auto& quote : quotes_) {
        if (same_symbol(quote.symbol, symbol)) {
            slot = &quote;
            break;
        }
    }
    if (slot == nullptr) {
        ProviderQuote fresh{};
        fresh.symbol.assign(symbol.data(), symbol.size());
        fresh.first_ns = receive_ns;
        fresh.last_ns  = receive_ns;
        fresh.bid      = bid;
        fresh.ask      = ask;
        quotes_.push_back(std::move(fresh));
        slot = &quotes_.back();
    }
    if (receive_ns >= slot->last_ns) {
        slot->last_ns = receive_ns;
        slot->bid     = bid;
        slot->ask     = ask;
    }
    if (slot->first_ns == 0 || receive_ns < slot->first_ns)
        slot->first_ns = receive_ns;
    ++slot->count;

    if (first_quote_ns_ == 0 || receive_ns < first_quote_ns_)
        first_quote_ns_ = receive_ns;
    if (receive_ns > last_quote_ns_) last_quote_ns_ = receive_ns;
    ++quote_count_;
}
Provider* ProviderRegistry::add(const ProviderSpec& spec, std::string* error) {
    const auto fail = [&](const std::string& message) -> Provider* {
        if (error != nullptr) *error = message;
        return nullptr;
    };
    if (spec.venue_id == 0) return fail("provider venue_id must be > 0");
    if (!valid_role(spec.role)) return fail("provider role is invalid");
    for (const auto& existing : providers_) {
        if (existing->venue_id() != spec.venue_id) continue;
        if (existing->role() == spec.role) return existing.get();
        return fail("venue " + std::to_string(spec.venue_id) +
                    " already registered as " + existing->role_name());
    }
    auto provider = std::unique_ptr<Provider>(new Provider(spec));
    Provider* result = provider.get();
    providers_.push_back(std::move(provider));
    return result;
}

Provider* ProviderRegistry::find(std::uint32_t venue_id) noexcept {
    for (auto& provider : providers_)
        if (provider->venue_id() == venue_id) return provider.get();
    return nullptr;
}

const Provider* ProviderRegistry::find(
    std::uint32_t venue_id) const noexcept {
    for (const auto& provider : providers_)
        if (provider->venue_id() == venue_id) return provider.get();
    return nullptr;
}

bool ProviderRegistry::observe(const TickData& tick) noexcept {
    Provider* provider = find(tick.venue_id);
    if (provider == nullptr) return false;
    provider->observe(tick);
    return true;
}

bool ProviderRegistry::observe(std::uint32_t venue_id, const char* symbol,
                               Nanos receive_ns, Px bid, Px ask) noexcept {
    Provider* provider = find(venue_id);
    if (provider == nullptr) return false;
    provider->observe(std::string_view(symbol != nullptr ? symbol : ""),
                      receive_ns, bid, ask);
    return true;
}

bool ProviderRegistry::all_quoted(std::string* missing) const {
    if (missing != nullptr) missing->clear();
    std::string gaps;
    const auto append_gap = [&](const Provider& provider,
                                std::string_view symbol) {
        if (!gaps.empty()) gaps += ", ";
        gaps += provider.role_name();
        gaps += ":";
        gaps += std::to_string(provider.venue_id());
        gaps += "(";
        gaps += provider.spec().name;
        gaps += " / ";
        gaps += std::string(symbol);
        gaps += ")";
    };

    bool ready = true;
    for (const auto& provider : providers_) {
        if (!provider->live()) continue;
        bool provider_ready = true;
        const auto& served = provider->spec().symbols;
        if (served.empty()) {
            provider_ready = provider->quoted();
        } else {
            for (const auto& symbol : served) {
                if (!provider->quoted_for(symbol)) {
                    provider_ready = false;
                    break;
                }
            }
        }
        if (provider_ready) continue;
        ready = false;
        if (missing == nullptr) return false;
        if (served.empty()) {
            append_gap(*provider, "*");
        } else {
            for (const auto& symbol : served)
                if (!provider->quoted_for(symbol))
                    append_gap(*provider, symbol);
        }
    }
    if (missing != nullptr) *missing = std::move(gaps);
    return ready;
}

std::size_t ProviderRegistry::live_count() const noexcept {
    std::size_t count = 0;
    for (const auto& provider : providers_)
        if (provider->live()) ++count;
    return count;
}

std::size_t ProviderRegistry::quoted_live_count() const noexcept {
    std::size_t count = 0;
    for (const auto& provider : providers_) {
        if (!provider->live()) continue;
        bool quoted = true;
        const auto& served = provider->spec().symbols;
        if (served.empty()) {
            quoted = provider->quoted();
        } else {
            for (const auto& symbol : served) {
                if (!provider->quoted_for(symbol)) {
                    quoted = false;
                    break;
                }
            }
        }
        if (quoted) ++count;
    }
    return count;
}

std::size_t ProviderRegistry::count_role(ProviderRole role) const noexcept {
    std::size_t count = 0;
    for (const auto& provider : providers_)
        if (provider->role() == role) ++count;
    return count;
}

std::vector<Provider*> ProviderRegistry::by_role(ProviderRole role) {
    std::vector<Provider*> out;
    for (auto& provider : providers_)
        if (provider->role() == role) out.push_back(provider.get());
    return out;
}

std::vector<const Provider*> ProviderRegistry::by_role(
    ProviderRole role) const {
    std::vector<const Provider*> out;
    for (const auto& provider : providers_)
        if (provider->role() == role) out.push_back(provider.get());
    return out;
}

std::vector<std::uint32_t> ProviderRegistry::venue_ids(
    ProviderRole role) const {
    std::vector<std::uint32_t> out;
    for (const auto& provider : providers_)
        if (provider->role() == role) out.push_back(provider->venue_id());
    return out;
}
std::string provider_default_connector(const AppConfig& cfg,
                                       ProviderRole role,
                                       std::uint32_t venue_id) {
    if (role == ProviderRole::Backtest) return "backtest";
    if (role == ProviderRole::Signal) return "reference-tcp";
    if (role == ProviderRole::Slow) {
        if (cfg.order_venue.empty() || cfg.order_venue == "stub")
            return "stub";
        if (cfg.order_venue == "ea") return "mt5-ea";
        if (cfg.order_venue == "cfixapi") return "cfix";
        return cfg.order_venue;
    }
    if (venue_id != cfg.fast_venue_id) return "tcp";
    const std::string mode = lower_copy(cfg.mode);
    if (mode == "replay") return "replay";
    if (mode == "cfix") return "cfix-quote";
    if (mode == "cfix-demo") return "replay";
    if (mode == "hftfeed") return "hftfeed-fix";
    if (mode == "udp") return "udp";
    if (mode == "dpdk") return "dpdk";
    if (mode == "twoleg") return "mt5-ea";
    return mode.empty() ? "market-data" : mode;
}

std::string provider_default_name(const AppConfig& cfg, ProviderRole role,
                                  std::uint32_t venue_id) {
    if (role == ProviderRole::Fast && venue_id == cfg.fast_venue_id)
        return cfg.fast_venue_name;
    if (role == ProviderRole::Slow) {
        if (venue_id == cfg.slow_venue_id) return cfg.slow_venue_name;
        if (venue_id == cfg.legb_venue_id) return cfg.legb_venue_name;
    }
    return std::string(provider_role_name(role)) + " venue " +
           std::to_string(venue_id);
}

bool build_provider_registry(const AppConfig& cfg,
                             const ProviderBuildInput& input,
                             ProviderRegistry& out,
                             std::string* error) {
    out.clear();
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) *error = message;
        return false;
    };
    if (input.symbols.empty()) return fail("provider registry needs symbols");
    if (input.slow.empty())
        return fail("provider registry needs a SLOW venue");

    for (const auto& symbol : input.symbols) {
        if (symbol.empty())
            return fail("provider registry symbol is empty");
        if (symbol == "*")
            return fail("provider registry symbol '*' is invalid");
        if (symbol.find_first_of("=,: \t") != std::string::npos)
            return fail("provider registry symbol '" + symbol +
                        "' has an invalid character");
    }

    if (!cfg.providers.empty()) {
        std::vector<std::uint32_t> declared;
        for (const auto& raw : split_list(cfg.providers)) {
            const std::string item = trim_copy(raw);
            if (item.empty()) continue;
            const std::size_t sep = item.find(':');
            if (sep == std::string::npos || sep == 0 ||
                sep + 1 >= item.size())
                return fail("providers entry '" + item +
                            "' must be ROLE:VENUE");
            ProviderRole role = ProviderRole::Fast;
            if (!parse_provider_role(
                    std::string_view(item).substr(0, sep), role))
                return fail("providers entry '" + item +
                            "' has an unknown role");
            std::uint32_t venue_id = 0;
            if (!parse_u32(std::string_view(item).substr(sep + 1),
                           venue_id))
                return fail("providers entry '" + item +
                            "' has an invalid venue id");
            if (contains_id(declared, venue_id))
                return fail("provider venue " + std::to_string(venue_id) +
                            " is declared more than once");
            if (role != ProviderRole::Backtest) {
                if (!input.feed_venues.empty() &&
                    !contains_id(input.feed_venues, venue_id))
                    return fail("provider " +
                                std::string(provider_role_name(role)) + ":" +
                                std::to_string(venue_id) +
                                " has no configured feed source");
                if (role == ProviderRole::Slow &&
                    !input.execution_venues.empty() &&
                    !contains_id(input.execution_venues, venue_id))
                    return fail("SLOW provider " +
                                std::to_string(venue_id) +
                                " has no configured execution route");
            }
            ProviderSpec spec{};
            if (!make_spec(cfg, role, venue_id, input, spec, error))
                return false;
            if (out.add(spec, error) == nullptr) return false;
            declared.push_back(venue_id);
        }
    }

    const auto add_auto = [&](ProviderRole role,
                              const std::vector<std::uint32_t>& ids) {
        for (const auto venue_id : ids) {
            Provider* existing = out.find(venue_id);
            if (existing != nullptr) {
                if (existing->role() == role) continue;
                fail("venue " + std::to_string(venue_id) +
                     " is declared as " + existing->role_name() +
                     " but configuration makes it " +
                     provider_role_name(role));
                return false;
            }
            if (role != ProviderRole::Backtest) {
                if (!input.feed_venues.empty() &&
                    !contains_id(input.feed_venues, venue_id)) {
                    fail("provider " +
                         std::string(provider_role_name(role)) + ":" +
                         std::to_string(venue_id) +
                         " has no configured feed source");
                    return false;
                }
                if (role == ProviderRole::Slow &&
                    !input.execution_venues.empty() &&
                    !contains_id(input.execution_venues, venue_id)) {
                    fail("SLOW provider " + std::to_string(venue_id) +
                         " has no configured execution route");
                    return false;
                }
            }
            ProviderSpec spec{};
            if (!make_spec(cfg, role, venue_id, input, spec, error))
                return false;
            if (out.add(spec, error) == nullptr) return false;
        }
        return true;
    };

    if (!add_auto(ProviderRole::Fast, input.fast) ||
        !add_auto(ProviderRole::Signal, input.signal) ||
        !add_auto(ProviderRole::Slow, input.slow))
        return false;

    const auto fast_count = out.count_role(ProviderRole::Fast);
    const auto signal_count = out.count_role(ProviderRole::Signal);
    const auto slow_count = out.count_role(ProviderRole::Slow);
    const auto backtest_count = out.count_role(ProviderRole::Backtest);
    if (fast_count > 5)
        return fail("provider registry allows at most 5 FAST roles (got " +
                    std::to_string(fast_count) + ")");
    if (signal_count > 1)
        return fail("provider registry allows at most 1 SIGNAL role (got " +
                    std::to_string(signal_count) + ")");
    if (slow_count == 0)
        return fail("provider registry needs at least 1 SLOW venue");
    if (slow_count > 8)
        return fail("provider registry allows at most 8 SLOW roles (got " +
                    std::to_string(slow_count) + ")");
    if (backtest_count > 16)
        return fail("provider registry allows at most 16 BACKTEST roles (got " +
                    std::to_string(backtest_count) + ")");
    if (out.size() > 32)
        return fail("provider registry allows at most 32 providers (got " +
                    std::to_string(out.size()) + ")");
    return true;
}

} // namespace hft
