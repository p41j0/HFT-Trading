// S2 Provider Registry: offline tests for roles, stable handles, quote state,
// Start fail-closed readiness and the legacy/explicit config builder.
#include "hft/config.hpp"
#include "hft/provider_registry.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace hft;

namespace {

int failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

ProviderSpec make_spec(ProviderRole role, std::uint32_t venue_id,
                       std::vector<std::string> symbols) {
    ProviderSpec spec{};
    spec.role     = role;
    spec.venue_id = venue_id;
    spec.symbols  = std::move(symbols);
    return spec;
}

TickData make_tick(std::uint32_t venue_id, const char* symbol, Nanos ts,
                   Px bid, Px ask) {
    TickData tick{};
    tick.venue_id      = venue_id;
    tick.receive_ts_ns = ts;
    tick.bid           = bid;
    tick.ask           = ask;
    std::snprintf(tick.symbol, sizeof(tick.symbol), "%s", symbol);
    return tick;
}

bool contains_text(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // 1. Stable handles, roles, duplicate rules, quote state and freshness.
    {
        ProviderRegistry registry;
        std::string error;
        CHECK(registry.add(make_spec(ProviderRole::Fast, 1, {"EURUSD"}),
                           &error) != nullptr);
        CHECK(registry.add(make_spec(ProviderRole::Signal, 4, {"EURUSD"}),
                           &error) != nullptr);
        CHECK(registry.add(make_spec(ProviderRole::Slow, 2, {"EURUSD"}),
                           &error) != nullptr);
        CHECK(registry.add(make_spec(ProviderRole::Backtest, 9,
                                      {"EURUSD"}),
                           &error) != nullptr);
        CHECK(registry.size() == 4);
        CHECK(registry.live_count() == 3);

        const Provider* fast = registry.find(1);
        const Provider* signal = registry.find(4);
        const Provider* slow = registry.find(2);
        const Provider* backtest = registry.find(9);
        CHECK(fast != nullptr && fast->role() == ProviderRole::Fast);
        CHECK(signal != nullptr && signal->role() == ProviderRole::Signal);
        CHECK(slow != nullptr && slow->role() == ProviderRole::Slow);
        CHECK(backtest != nullptr && !backtest->live());
        CHECK(registry.find(404) == nullptr);

        // Same id and same role is idempotent; same id and another role fails.
        const std::size_t before = registry.size();
        CHECK(registry.add(make_spec(ProviderRole::Fast, 1, {"EURUSD"}),
                           &error) != nullptr);
        CHECK(registry.size() == before);
        CHECK(registry.add(make_spec(ProviderRole::Slow, 1, {"EURUSD"}),
                           &error) == nullptr);
        CHECK(contains_text(error, "already registered as FAST"));
        CHECK(registry.add(make_spec(ProviderRole::Fast, 0, {"EURUSD"}),
                           &error) == nullptr);
        CHECK(contains_text(error, "venue_id"));

        std::string missing = "sentinel";
        CHECK(!registry.all_quoted(&missing));
        CHECK(contains_text(missing, "FAST:1"));
        CHECK(contains_text(missing, "SIGNAL:4"));
        CHECK(contains_text(missing, "SLOW:2"));
        CHECK(!contains_text(missing, "BACKTEST:9"));
        CHECK(!registry.all_quoted(nullptr));

        CHECK(!registry.observe(99, "EURUSD", 10, 100, 101)); // unknown venue
        CHECK(registry.observe(1, "EURUSD", 0, 0, 0));        // invalid quote
        CHECK(!fast->quoted());
        CHECK(registry.observe(1, "EURUSD", 100, 108450000,
                                108455000));
        CHECK(fast->quoted());
        CHECK(fast->quoted_for("EURUSD"));
        CHECK(!fast->quoted_for("XAUUSD"));
        CHECK(fast->quote_count() == 1);
        CHECK(fast->first_quote_ns() == 100);
        CHECK(fast->last_quote_ns() == 100);
        std::string partial;
        CHECK(!registry.all_quoted(&partial));
    }
    // 2. Start readiness is per served symbol; BACKTEST never gates live Start.
    {
        ProviderRegistry registry;
        std::string error;
        CHECK(registry.add(make_spec(ProviderRole::Fast, 1, {"EURUSD"}),
                           &error) != nullptr);
        CHECK(registry.add(make_spec(ProviderRole::Slow, 2, {"EURUSD"}),
                           &error) != nullptr);
        CHECK(registry.add(make_spec(ProviderRole::Backtest, 9,
                                      {"EURUSD"}),
                           &error) != nullptr);

        CHECK(registry.size() == 3);
        CHECK(registry.live_count() == 2);
        CHECK(!registry.all_quoted(nullptr));
        CHECK(registry.observe(
            make_tick(1, "EURUSD", 1000, 108450000, 108455000)));
        CHECK(registry.observe(
            make_tick(2, "EURUSD", 1200, 108450000, 108455000)));
        CHECK(registry.all_quoted(nullptr));
        CHECK(registry.quoted_live_count() == 2);
        CHECK(registry.find(1)->quote_count() == 1);

        CHECK(registry.find(1)->fresh_for("EURUSD", 1100, 100));
        CHECK(registry.find(1)->fresh_for("EURUSD", 1500, 500));
        CHECK(!registry.find(1)->fresh_for("EURUSD", 1500, 499));
        CHECK(registry.find(1)->fresh_for("EURUSD", 1500, 0));
        CHECK(!registry.find(1)->fresh_for("XAUUSD", 1000, 1000));
        CHECK(registry.find(1)->quote_for("EURUSD") != nullptr);
        CHECK(registry.find(1)->quote_for("XAUUSD") == nullptr);
    }

    // 3. Explicit metadata overrides defaults without changing the role set.
    {
        AppConfig cfg;
        cfg.mode = "replay";
        cfg.fast_venue_id   = 1;
        cfg.fast_venue_name = "FastX";
        cfg.slow_venue_id   = 2;
        cfg.slow_venue_name = "SlowY";
        cfg.order_venue     = "stub";
        cfg.providers       = "BACKTEST:99";
        cfg.raw =
            "\"provider.99.name\":\"ReplaySweep\","
            "\"provider.99.connector\":\"csv\","
            "\"provider.99.symbol_map\":\"EURUSD=EURUSD.m\","
            "\"provider.99.exec_policy\":\"sim\","
            "\"provider.99.symbols\":\"EURUSD\"";

        ProviderBuildInput input;
        input.symbols = {"EURUSD"};
        input.fast    = {1};
        input.slow    = {2};
        input.feed_venues = {1, 2};
        input.execution_venues = {2};

        ProviderRegistry registry;
        std::string error;
        CHECK(build_provider_registry(cfg, input, registry, &error));
        CHECK(registry.size() == 3);
        CHECK(registry.count_role(ProviderRole::Fast) == 1);
        CHECK(registry.count_role(ProviderRole::Slow) == 1);
        CHECK(registry.count_role(ProviderRole::Backtest) == 1);

        const Provider* fast = registry.find(1);
        const Provider* slow = registry.find(2);
        const Provider* replay = registry.find(99);
        CHECK(fast != nullptr && fast->spec().name == "FastX");
        CHECK(fast != nullptr && fast->spec().connector_type == "replay");
        CHECK(slow != nullptr && slow->spec().name == "SlowY");
        CHECK(slow != nullptr && slow->spec().connector_type == "stub");
        CHECK(replay != nullptr && replay->spec().name == "ReplaySweep");
        CHECK(replay != nullptr && replay->spec().connector_type == "csv");
        CHECK(replay != nullptr && replay->spec().symbol_map ==
                                      "EURUSD=EURUSD.m");
        CHECK(replay != nullptr && replay->spec().exec_policy == "sim");
        CHECK(replay != nullptr && !replay->live());
    }

    // Build with legacy roles, then explicit symbol metadata on a live provider.
    {
        AppConfig cfg;
        cfg.mode            = "replay";
        cfg.fast_venue_id   = 1;
        cfg.slow_venue_id   = 2;
        cfg.order_venue     = "stub";
        cfg.fast_venue_name = "FastA";
        cfg.slow_venue_name = "SlowB";
        cfg.providers       = "FAST:1";
        cfg.raw             = "\"provider.1.symbols\":\"EURUSD\"";

        ProviderBuildInput input;
        input.symbols   = {"EURUSD", "XAUUSD"};
        input.fast      = {1};
        input.slow      = {2};
        input.feed_venues = {1, 2};
        input.execution_venues = {2};

        ProviderRegistry registry;
        std::string error;
        CHECK(build_provider_registry(cfg, input, registry, &error));
        CHECK(registry.find(1) != nullptr);
        CHECK(registry.find(1)->spec().symbols.size() == 1);
        CHECK(registry.find(1)->serves("EURUSD"));
        CHECK(!registry.find(1)->serves("XAUUSD"));

        // The configured symbol list still gates Start, but only on the
        // subset the provider declared as served.
        CHECK(registry.observe(
            make_tick(1, "XAUUSD", 100, 200000000000, 200000001000)));
        CHECK(!registry.all_quoted(nullptr));
        CHECK(registry.observe(
            make_tick(1, "EURUSD", 200, 108450000, 108455000)));
        CHECK(registry.observe(
            make_tick(2, "XAUUSD", 300, 200000000000, 200000001000)));
        CHECK(registry.observe(
            make_tick(2, "EURUSD", 300, 108450000, 108455000)));
        CHECK(registry.size() == 2);
        CHECK(registry.find(2)->spec().symbols.size() == 2);
        CHECK(registry.find(2)->quoted_for("XAUUSD"));
        CHECK(registry.all_quoted(nullptr));
    }

    // 4. Malformed roles / feed / execution wiring must fail closed.
    {
        AppConfig cfg;
        cfg.mode        = "replay";
        cfg.order_venue = "stub";
        ProviderBuildInput input;
        input.symbols = {"EURUSD"};
        input.fast    = {1};
        input.slow    = {2};
        input.feed_venues = {1, 2};
        input.execution_venues = {2};

        ProviderRegistry registry;
        std::string error;
        cfg.providers = "BROKER:1";
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "unknown role"));

        cfg.providers = "FAST:1,SLOW:1";
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "more than once"));

        cfg.providers.clear();
        input.fast = {9};
        input.feed_venues = {1, 2};
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "FAST:9"));
        CHECK(contains_text(error, "feed source"));

        input.fast = {1};
        input.feed_venues = {1, 2};
        input.slow = {7};
        input.feed_venues = {1, 2, 7 };
        input.execution_venues = {2};
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "SLOW provider 7"));
        CHECK(contains_text(error, "execution route"));

        input.slow = {2};
        input.execution_venues = {2};
        cfg.providers = "FAST:1";
        cfg.raw = "\"provider.1.symbols\":\"GBPUSD\"";
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "unknown symbol"));

        cfg.raw = "\"provider.1.symbols\":\"*,EURUSD\"";
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "wildcard must be alone"));
    }

    // 5. Role-count caps.
    {
        AppConfig cfg;
        cfg.mode        = "replay";
        cfg.order_venue = "stub";
        ProviderBuildInput input;
        input.symbols = {"EURUSD"};
        input.slow    = {20};
        input.feed_venues = {20};
        input.execution_venues = {20};
        for (std::uint32_t id = 1; id <= 6; ++id) {
            input.fast.push_back(id);
            input.feed_venues.push_back(id);
        }
        ProviderRegistry registry;
        std::string error;
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "at most 5 FAST"));

        input.fast = {1};
        input.signal = {2, 3};
        input.feed_venues.push_back(2);
        input.feed_venues.push_back(3);
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "at most 1 SIGNAL"));
    }

    // 6. BACKTEST metadata is optional at Start, but its role cap is enforced.
    {
        AppConfig cfg;
        cfg.mode        = "replay";
        cfg.order_venue = "stub";
        cfg.providers = "BACKTEST:101,BACKTEST:102,BACKTEST:103,"
                        "BACKTEST:104,BACKTEST:105,BACKTEST:106,"
                        "BACKTEST:107,BACKTEST:108,BACKTEST:109,"
                        "BACKTEST:110,BACKTEST:111,BACKTEST:112,"
                        "BACKTEST:113,BACKTEST:114,BACKTEST:115,"
                        "BACKTEST:116,BACKTEST:117";
        ProviderBuildInput input;
        input.symbols = {"EURUSD"};
        input.slow    = {2};
        input.feed_venues = {2};
        input.execution_venues = {2};

        ProviderRegistry registry;
        std::string error;
        CHECK(!build_provider_registry(cfg, input, registry, &error));
        CHECK(contains_text(error, "at most 16 BACKTEST"));
    }


    // 7. AppConfig parses the optional providers roster (flat JSON).
    {
        const auto path = std::filesystem::temp_directory_path() /
                          "hft_s2_provider_config_test.json";
        {
            std::ofstream out(path, std::ios::binary);
            out << "{\"mode\":\"replay\","
                   "\"providers\":\"FAST:1,SIGNAL:4,SLOW:2\"}";
        }
        bool loaded = false;
        const AppConfig cfg = load_app_config(path.string(), &loaded);
        CHECK(loaded);
        CHECK(cfg.providers == "FAST:1,SIGNAL:4,SLOW:2");

        std::error_code cleanup_error;
        std::filesystem::remove(path, cleanup_error);
    }

if (failures == 0) std::printf("ALL PROVIDER TESTS PASSED\n");
    return failures == 0 ? 0 : 1;
}
