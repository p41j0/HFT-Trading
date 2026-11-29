#include "hft/connector_catalogue.hpp"

#include <cstdio>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char* what, int line) {
    if (ok) return;
    std::printf("FAIL line %d: %s\n", line, what);
    ++failures;
}

#define CHECK(x) check((x), #x, __LINE__)

bool has_text(const std::string& text, std::string_view needle) {
    return text.find(needle) != std::string::npos;
}

bool all_ascii(std::string_view text) {
    for (const char c : text) {
        if (c == '\n') continue;
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

hft::ConnectorRoute fix_route() {
    hft::ConnectorRoute r;
    r.host = "fix.lmax.example";
    r.port = 443;
    r.tls = true;
    r.tls_version = "TLS12";
    r.sender_comp_id = "CLIENT1";
    r.target_comp_id = "LMXSERVER";
    r.sender_sub_id = "QUOTE";
    r.target_sub_id = "QUOTE";
    r.username = "trader01";
    r.account = "ACC-1";
    r.heart_bt_int = 30;
    r.password_env = "LMAX_FIX_PASSWORD";
    r.symbol_map = "XAUUSD=XAUUSD";
    r.symbol_suffix = ".v";
    return r;
}

hft::ConnectorRoute crypto_route() {
    hft::ConnectorRoute r;
    r.host = "api.binance.com";
    r.port = 443;
    r.tls = true;
    r.tls_version = "TLS12";
    r.api_key_env = "BINANCE_API_KEY";
    r.api_secret_env = "BINANCE_API_SECRET";
    r.rest_path = "/api/v3";
    r.ws_path = "/ws";
    r.symbol_map = "XAUUSD=XAUTUSDT";
    return r;
}

hft::ConnectorRoute itch_route() {
    hft::ConnectorRoute r;
    r.host = "itch.fastmatch.example";
    r.port = 9001;
    r.tls = false;
    r.udp = true;
    r.username = "trader01";
    r.password_env = "FASTMATCH_ITCH_PASSWORD";
    r.multicast_group = "239.1.2.3";
    r.interface_name = "eth0";
    r.symbol_map = "EURUSD=EUR/USD";
    return r;
}

hft::ConnectorRoute ea_route() {
    hft::ConnectorRoute r;
    r.host = "127.0.0.1";
    r.port = 20003;
    r.executor_port = 21003;
    r.token_env = "MT4_EA_TOKEN";
    r.magic_base = 1000000;
    r.symbol_suffix = "";
    r.symbol_map = "XAUUSD=XAUUSD";
    return r;
}

hft::ConnectorRoute ct_route() {
    hft::ConnectorRoute r;
    r.host = "demo.ctraderapi.com";
    r.port = 5035;
    r.tls = true;
    r.tls_version = "TLS12";
    r.client_secret_env = "CTRADER_CLIENT_SECRET";
    r.access_token_env = "CTRADER_ACCESS_TOKEN";
    r.account = "12345678";
    r.symbol_map = "EURUSD=1,XAUUSD=41";
    return r;
}

bool has_blocker(const hft::ConnectorValidation& validation,
                 std::string_view needle) {
    for (const auto& item : validation.blockers)
        if (has_text(item, needle)) return true;
    return false;
}

bool has_deferred(const hft::ConnectorValidation& validation,
                  std::string_view needle) {
    for (const auto& item : validation.deferred)
        if (has_text(item, needle)) return true;
    return false;
}

} // namespace

int main() {
    // 1. Name and parse round-trips.
    {
        CHECK(std::string(hft::connector_protocol_name(
                  hft::ConnectorProtocol::CFix)) == "cFIX");
        CHECK(std::string(hft::connector_protocol_name(
                  hft::ConnectorProtocol::Fix44)) == "FIX 4.4");
        CHECK(std::string(hft::connector_protocol_name(
                  hft::ConnectorProtocol::Unknown)) == "Unknown");
        CHECK(std::string(hft::connector_family_name(
                  hft::ConnectorFamily::NativeFeed)) == "Native feed");
        CHECK(std::string(hft::connector_direction_name(
                  hft::ConnectorDirection::Both)) == "quotes+orders");
        CHECK(std::string(hft::connector_maturity_name(
                  hft::ConnectorMaturity::Deferred)) == "deferred");
        CHECK(std::string(hft::connector_session_kind_name(
                  hft::ConnectorSessionKind::MetaTraderEa)) ==
              "metatrader-ea");

        hft::ConnectorProtocol protocol = hft::ConnectorProtocol::Unknown;
        CHECK(hft::parse_connector_protocol("FIX4.4", protocol));
        CHECK(protocol == hft::ConnectorProtocol::Fix44);
        CHECK(hft::parse_connector_protocol("ctrader-open-api", protocol));
        CHECK(protocol == hft::ConnectorProtocol::CTraderApi);
        CHECK(hft::parse_connector_protocol(
              "rest+weBsocket", protocol));
        CHECK(protocol == hft::ConnectorProtocol::RestAndWebSocket);
        CHECK(!hft::parse_connector_protocol("no-such-protocol", protocol));

        hft::ConnectorFamily family = hft::ConnectorFamily::Unknown;
        CHECK(hft::parse_connector_family("native feed", family));
        CHECK(family == hft::ConnectorFamily::NativeFeed);
        CHECK(hft::parse_connector_family("not-a-family", family) == false);
        CHECK(hft::parse_connector_family("itch", family));
        CHECK(family == hft::ConnectorFamily::Itch);

        hft::ConnectorMaturity maturity = hft::ConnectorMaturity::Native;
        CHECK(hft::parse_connector_maturity("cataloged", maturity));
        CHECK(maturity == hft::ConnectorMaturity::Catalogued);
        CHECK(hft::parse_connector_maturity("TEMPLATE", maturity));
        CHECK(maturity == hft::ConnectorMaturity::Template);
        CHECK(!hft::parse_connector_maturity("live", maturity));
    }

    // 2. Environment-name and loopback guards.
    {
        CHECK(hft::connector_env_name_valid("LMAX_FIX_PASSWORD"));
        CHECK(hft::connector_env_name_valid("_TOKEN"));
        CHECK(hft::connector_env_name_valid("A1"));
        CHECK(!hft::connector_env_name_valid(""));
        CHECK(!hft::connector_env_name_valid("lmax_password"));
        CHECK(!hft::connector_env_name_valid("1TOKEN"));
        CHECK(!hft::connector_env_name_valid("LMAX-PASSWORD"));
        CHECK(!hft::connector_env_name_valid("LMAX PASSWORD"));
        CHECK(!hft::connector_env_name_valid("secret=value"));
        CHECK(!hft::connector_env_name_valid(std::string(65, 'A')));

        CHECK(hft::connector_loopback_host("127.0.0.1"));
        CHECK(hft::connector_loopback_host("127.9.8.7"));
        CHECK(!hft::connector_loopback_host("LOCALHOST"));
        CHECK(!hft::connector_loopback_host("::1"));
        CHECK(!hft::connector_loopback_host("[::1]"));
        CHECK(!hft::connector_loopback_host("192.168.1.2"));
        CHECK(!hft::connector_loopback_host("127.0.0.256"));
        CHECK(!hft::connector_loopback_host("127.0.0"));
        CHECK(!hft::connector_loopback_host("example.com"));
        CHECK(!hft::connector_loopback_host(""));
    }

    // 3. Stable default environment names.
    {
        CHECK(hft::connector_default_password_env("lmax_fix") ==
              "LMAX_FIX_PASSWORD");
        CHECK(hft::connector_default_api_key_env("binance") ==
              "BINANCE_API_KEY");
        CHECK(hft::connector_default_api_secret_env("binance") ==
              "BINANCE_API_SECRET");
        CHECK(hft::connector_default_token_env("mt4_ea") == "EA_AUTH_TOKEN");
        CHECK(hft::connector_default_token_env("mt5_ea") == "EA_AUTH_TOKEN");
        CHECK(hft::connector_default_password_env("24exchange") ==
              "HFT_24EXCHANGE_PASSWORD");

        for (const auto& row : hft::connector_catalogue()) {
            CHECK(hft::connector_env_name_valid(
                hft::connector_default_password_env(row.id)));
            CHECK(hft::connector_env_name_valid(
                hft::connector_default_api_key_env(row.id)));
            CHECK(hft::connector_env_name_valid(
                hft::connector_default_api_secret_env(row.id)));
            CHECK(hft::connector_env_name_valid(
                hft::connector_default_token_env(row.id)));
        }
    }

    // 4. Catalogue breadth and invariants.
    {
        const auto& rows = hft::connector_catalogue();
        CHECK(rows.size() == 49);

        std::set<std::string> ids;
        std::set<std::string> displays;
        std::set<std::string> docs;
        std::size_t native_count = 0;
        std::size_t template_count = 0;
        std::size_t catalogued_count = 0;
        std::size_t deferred_count = 0;

        for (const auto& row : rows) {
            CHECK(!row.id.empty());
            CHECK(!row.display.empty());
            CHECK(all_ascii(row.id));
            CHECK(all_ascii(row.display));
            CHECK(all_ascii(row.notes));
            CHECK(all_ascii(row.source_doc));
            CHECK(ids.insert(row.id).second);
            CHECK(displays.insert(row.display).second);
            if (!row.source_doc.empty()) {
                CHECK(has_text(row.source_doc, "-"));
                CHECK(row.source_doc.find('/') == std::string::npos);
                CHECK(row.source_doc.find('\\') == std::string::npos);
                CHECK(row.source_doc.find(".txt") == std::string::npos);
                docs.insert(row.source_doc);
            }
            bool id_ok = !row.id.empty() &&
                         ((row.id.front() >= 'a' && row.id.front() <= 'z') ||
                          (row.id.front() >= '0' && row.id.front() <= '9'));
            for (const char c : row.id) {
                if (!((c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '_'))
                    id_ok = false;
            }
            CHECK(id_ok);
            CHECK(row.notes.size() <= 260);
            if (row.maturity != hft::ConnectorMaturity::Native)
                CHECK(!row.source_doc.empty());
            if (row.session == hft::ConnectorSessionKind::CryptoApi ||
                row.session == hft::ConnectorSessionKind::CtOpenApi)
                CHECK(row.tls_default);
            if (row.session == hft::ConnectorSessionKind::Fix44 ||
                row.session == hft::ConnectorSessionKind::Itch ||
                row.session == hft::ConnectorSessionKind::MetaTraderEa)
                CHECK(!row.tls_default);

            switch (row.maturity) {
                case hft::ConnectorMaturity::Native:
                    ++native_count;
                    CHECK(!row.provider_connector.empty());
                    break;
                case hft::ConnectorMaturity::Template:
                    ++template_count;
                    CHECK(row.provider_connector.empty());
                    CHECK(row.session != hft::ConnectorSessionKind::None);
                    break;
                case hft::ConnectorMaturity::Catalogued:
                    ++catalogued_count;
                    CHECK(row.session == hft::ConnectorSessionKind::None);
                    break;
                case hft::ConnectorMaturity::Deferred:
                    ++deferred_count;
                    CHECK(row.session == hft::ConnectorSessionKind::None);
                    break;
            }
        }

        CHECK(native_count == 10);
        CHECK(template_count == 30);
        CHECK(catalogued_count == 8);
        CHECK(deferred_count == 1);
        CHECK(docs.size() == 41);
        CHECK(ids.count("remote") == 1);
        CHECK(ids.count("24exchange") == 1);
        CHECK(ids.count("ctrader_fix") == 1);
        CHECK(ids.count("mt5_ea") == 1);
        CHECK(ids.count("mt4_ea") == 1);

        const auto* lmax_fix = hft::find_connector("LMAX_FIX");
        CHECK(lmax_fix != nullptr);
        CHECK(lmax_fix != nullptr && lmax_fix->id == "lmax_fix");
        CHECK(hft::find_connector("") == nullptr);
        CHECK(hft::find_connector("no_such_connector") == nullptr);
        CHECK(hft::find_connector("cTrader FIX") == nullptr);
    }

    // 5. Filtering and deterministic sorting.
    {
        hft::ConnectorFilter all;
        all.deferred = true;
        auto all_rows = hft::connector_view(all, hft::ConnectorSort::Name);
        CHECK(all_rows.size() == 49);
        CHECK(all_rows.front()->id == "24exchange");
        CHECK(all_rows.back()->id == "xtrd");

        hft::ConnectorFilter default_filter;
        CHECK(hft::connector_view(default_filter, hft::ConnectorSort::Name)
                  .size() == 48); // deferred is hidden by default

        hft::ConnectorFilter text_filter;
        text_filter.text = "LMAX";
        text_filter.deferred = true;
        CHECK(hft::connector_view(text_filter, hft::ConnectorSort::Name)
                  .size() == 2);

        text_filter.text = "itch";
        CHECK(hft::connector_view(text_filter, hft::ConnectorSort::Name)
                  .size() == 1);

        text_filter.text = "cboe";
        CHECK(hft::connector_view(text_filter, hft::ConnectorSort::Name)
                  .size() == 1);

        text_filter.text = "no such venue";
        CHECK(hft::connector_view(text_filter, hft::ConnectorSort::Name)
                  .empty());

        hft::ConnectorFilter fix_only;
        fix_only.ct_trader = false;
        fix_only.api = false;
        fix_only.itch = false;
        fix_only.ea = false;
        fix_only.server = false;
        fix_only.native_feed = false;
        fix_only.replay = false;
        fix_only.remote = false;
        fix_only.universal = false;
        fix_only.deferred = true;
        CHECK(hft::connector_view(fix_only, hft::ConnectorSort::Name).size() ==
              31);

        hft::ConnectorFilter api_only;
        api_only.fix = false;
        api_only.ct_trader = false;
        api_only.itch = false;
        api_only.ea = false;
        api_only.server = false;
        api_only.native_feed = false;
        api_only.replay = false;
        api_only.remote = false;
        api_only.universal = false;
        api_only.deferred = true;
        CHECK(hft::connector_view(api_only, hft::ConnectorSort::Name).size() ==
              6);

        hft::ConnectorFilter ct_only;
        ct_only.fix = false;
        ct_only.api = false;
        ct_only.itch = false;
        ct_only.ea = false;
        ct_only.server = false;
        ct_only.native_feed = false;
        ct_only.replay = false;
        ct_only.remote = false;
        ct_only.universal = false;
        ct_only.deferred = true;
        CHECK(hft::connector_view(ct_only, hft::ConnectorSort::Name).size() ==
              1);

        hft::ConnectorFilter itch_only;
        itch_only.fix = false;
        itch_only.ct_trader = false;
        itch_only.api = false;
        itch_only.ea = false;
        itch_only.server = false;
        itch_only.native_feed = false;
        itch_only.replay = false;
        itch_only.remote = false;
        itch_only.universal = false;
        itch_only.deferred = true;
        CHECK(hft::connector_view(itch_only, hft::ConnectorSort::Name).size() ==
              1);

        hft::ConnectorFilter native_only;
        native_only.template_ready = false;
        native_only.catalogued = false;
        native_only.deferred = false;
        CHECK(hft::connector_view(native_only,
                                  hft::ConnectorSort::Maturity)
                  .size() == 10);

        hft::ConnectorFilter template_only;
        template_only.native = false;
        template_only.catalogued = false;
        template_only.deferred = false;
        CHECK(hft::connector_view(template_only,
                                  hft::ConnectorSort::Maturity)
                  .size() == 30);

        hft::ConnectorFilter catalogued_only;
        catalogued_only.native = false;
        catalogued_only.template_ready = false;
        catalogued_only.deferred = false;
        CHECK(hft::connector_view(catalogued_only,
                                  hft::ConnectorSort::Maturity)
                  .size() == 8);

        hft::ConnectorFilter deferred_only;
        deferred_only.native = false;
        deferred_only.template_ready = false;
        deferred_only.catalogued = false;
        deferred_only.deferred = true;
        CHECK(hft::connector_view(deferred_only,
                                  hft::ConnectorSort::Maturity)
                  .size() == 1);

        const auto first = hft::connector_view(all, hft::ConnectorSort::Name);
        const auto second = hft::connector_view(all, hft::ConnectorSort::Name);
        CHECK(first.size() == second.size());
        for (std::size_t i = 0; i < first.size() && i < second.size(); ++i)
            CHECK(first[i]->id == second[i]->id);
    }

    // 6. Symbol maps: exact, suffix fallback, duplicate refusal.
    {
        std::vector<std::pair<std::string, std::string>> pairs;
        std::string error;

        CHECK(hft::parse_connector_symbol_map("", pairs, &error));
        CHECK(pairs.empty());

        CHECK(hft::parse_connector_symbol_map(
            " XAUUSD = XAUUSDs , EURUSD = EURUSD ", pairs, &error));
        CHECK(pairs.size() == 2);
        CHECK(pairs[0].first == "XAUUSD" && pairs[0].second == "XAUUSDs");
        CHECK(pairs[1].first == "EURUSD" && pairs[1].second == "EURUSD");

        CHECK(hft::parse_connector_symbol_map(
            "A=B,,C=D, ,E=F", pairs, &error));
        CHECK(pairs.size() == 3);

        CHECK(!hft::parse_connector_symbol_map(
            "XAUUSD=A,xauusd=B", pairs, &error));
        CHECK(pairs.empty());
        CHECK(has_text(error, "duplicate"));

        CHECK(!hft::parse_connector_symbol_map("XAUUSD", pairs, &error));
        CHECK(pairs.empty());
        CHECK(has_text(error, "FROM=TO"));

        CHECK(!hft::parse_connector_symbol_map("XAU=A=B", pairs, &error));
        CHECK(has_text(error, "more than one"));

        CHECK(!hft::parse_connector_symbol_map("=A", pairs, &error));
        CHECK(has_text(error, "side must"));

        CHECK(!hft::parse_connector_symbol_map("A=", pairs, &error));
        CHECK(has_text(error, "side must"));

        CHECK(!hft::parse_connector_symbol_map(
            "A=\xE2\x82\xAC", pairs, &error));
        CHECK(has_text(error, "side must"));

        std::string many;
        for (int i = 0; i < 64; ++i) {
            if (i != 0) many += ",";
            many += "S" + std::to_string(i) + "=T" + std::to_string(i);
        }
        CHECK(hft::parse_connector_symbol_map(many, pairs, &error));
        CHECK(pairs.size() == 64);
        many += ",S64=T64";
        CHECK(!hft::parse_connector_symbol_map(many, pairs, &error));
        CHECK(has_text(error, "64"));
    }

    // 7. Symbol translation: exact wins, suffix is fallback.
    {
        std::string wire;
        std::string error;
        CHECK(hft::map_connector_symbol("XAUUSD=XAUUSDs", ".v", "xauusd",
                                        wire, &error));
        CHECK(wire == "XAUUSDs");
        CHECK(hft::map_connector_symbol("", ".v", "XAUUSD", wire, &error));
        CHECK(wire == "XAUUSD.v");
        CHECK(hft::map_connector_symbol("XAUUSD=EURUSD", ".v", "XAUUSD",
                                        wire, &error));
        CHECK(wire == "EURUSD");
        CHECK(hft::map_connector_symbol("", "", "EUR/USD", wire, &error));
        CHECK(wire == "EUR/USD");
        CHECK(hft::map_connector_symbol("", "", " XAUUSD ", wire, &error));
        CHECK(wire == "XAUUSD");

        CHECK(!hft::map_connector_symbol("", "", "", wire, &error));
        CHECK(has_text(error, "symbol is empty"));
        CHECK(!hft::map_connector_symbol("", "", "BAD SYMBOL", wire, &error));
        CHECK(wire.empty());
        CHECK(!hft::map_connector_symbol("", "XAU/USD", "XAUUSD", wire, &error));
        CHECK(has_text(error, "suffix"));
        CHECK(!hft::map_connector_symbol("XAUUSD", "", "XAUUSD", wire,
                                         &error));
        CHECK(has_text(error, "symbol_map"));
    }

    // 8. FIX 4.4 route validation is offline and fail-closed.
    {
        const auto* lmax = hft::find_connector("lmax_fix");
        CHECK(lmax != nullptr);
        if (lmax == nullptr) return 1;

        const hft::ConnectorRoute good = fix_route();
        const auto ready = hft::validate_connector_route(*lmax, good);
        CHECK(ready.ready);
        CHECK(ready.blockers.empty());
        CHECK(!ready.deferred.empty());
        CHECK(has_deferred(ready, "Trades Discovery"));
        CHECK(has_deferred(ready, "not run offline"));

        auto plain = good;
        plain.tls = false;
        const auto plain_result = hft::validate_connector_route(*lmax, plain);
        CHECK(plain_result.ready);
        CHECK(has_deferred(plain_result, "plain TCP"));

        auto bad = good;
        bad.host.clear();
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "host is required"));

        bad = good;
        bad.host = "https://fix.lmax.example";
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "host is not a valid network host"));

        bad = good;
        bad.port = 0;
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "port is required"));

        bad = good;
        bad.sender_comp_id.clear();
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "sender comp id"));

        bad = good;
        bad.target_comp_id = "bad comp";
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "target comp id"));

        bad = good;
        bad.sender_sub_id = "BAD SUB";
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "sender sub id"));

        bad = good;
        bad.username.clear();
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "username/logon"));

        bad = good;
        bad.account = std::string(65, 'A');
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "account must be"));

        bad = good;
        bad.heart_bt_int = 4;
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "heart_bt_int"));
        bad.heart_bt_int = 61;
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "heart_bt_int"));

        bad = good;
        bad.password_env = "hunter2Secret";
        const auto secret_validation =
            hft::validate_connector_route(*lmax, bad);
        CHECK(!secret_validation.ready);
        CHECK(has_blocker(secret_validation, "password_env"));
        CHECK(hft::connector_validation_text(secret_validation)
                  .find("hunter2Secret") == std::string::npos);

        bad = good;
        bad.tls_version = "TLS11";
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "TLS12"));

        bad = good;
        bad.symbol_map = "XAUUSD=A,XAUUSD=B";
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "duplicate"));

        bad = good;
        bad.symbol_suffix = "XAU/USD";
        CHECK(has_blocker(hft::validate_connector_route(*lmax, bad),
                          "symbol_suffix"));
    }

    // 9. Crypto API template requires TLS and env names only.
    {
        const auto* binance = hft::find_connector("binance");
        CHECK(binance != nullptr);
        if (binance == nullptr) return 1;
        CHECK(binance->session == hft::ConnectorSessionKind::CryptoApi);

        const hft::ConnectorRoute good = crypto_route();
        const auto ready = hft::validate_connector_route(*binance, good);
        CHECK(ready.ready);
        CHECK(ready.blockers.empty());
        CHECK(has_deferred(ready, "API-key"));

        auto bad = good;
        bad.tls = false;
        CHECK(has_blocker(hft::validate_connector_route(*binance, bad), "TLS"));

        bad = good;
        bad.tls_version = "TLS11";
        CHECK(has_blocker(hft::validate_connector_route(*binance, bad), "TLS12"));

        bad = good;
        bad.api_key_env.clear();
        CHECK(has_blocker(hft::validate_connector_route(*binance, bad),
                          "api_key_env"));

        bad = good;
        bad.api_secret_env = "abc123-secret";
        CHECK(has_blocker(hft::validate_connector_route(*binance, bad),
                          "api_secret_env"));

        bad = good;
        bad.rest_path = "api/v3";
        CHECK(has_blocker(hft::validate_connector_route(*binance, bad),
                          "rest_path"));

        bad = good;
        bad.ws_path = "//evil.example/ws";
        CHECK(has_blocker(hft::validate_connector_route(*binance, bad),
                          "ws_path"));

        bad = good;
        bad.ws_path = "/ws?token=value";
        CHECK(has_blocker(hft::validate_connector_route(*binance, bad),
                          "ws_path"));

        bad = good;
        bad.port = 0;
        CHECK(has_blocker(hft::validate_connector_route(*binance, bad),
                          "port is required"));
    }

    // 10. ITCH template is raw TCP/UDP with an optional multicast group.
    {
        const auto* fast = hft::find_connector("fastmatch_itch");
        CHECK(fast != nullptr);
        if (fast == nullptr) return 1;

        const hft::ConnectorRoute good = itch_route();
        const auto ready = hft::validate_connector_route(*fast, good);
        CHECK(ready.ready);
        CHECK(has_deferred(ready, "ITCH"));

        auto tcp = good;
        tcp.udp = false;
        tcp.multicast_group.clear();
        CHECK(hft::validate_connector_route(*fast, tcp).ready);

        auto group_tcp = good;
        group_tcp.udp = false;
        CHECK(has_blocker(hft::validate_connector_route(*fast, group_tcp),
                          "requires UDP"));

        auto bad = good;
        bad.tls = true;
        CHECK(has_blocker(hft::validate_connector_route(*fast, bad), "raw TCP"));

        bad = good;
        bad.username.clear();
        CHECK(has_blocker(hft::validate_connector_route(*fast, bad),
                          "ITCH login"));

        bad = good;
        bad.password_env = "fastmatch_lower";
        CHECK(has_blocker(hft::validate_connector_route(*fast, bad),
                          "password_env"));

        bad = good;
        bad.multicast_group = "223.1.2.3";
        CHECK(has_blocker(hft::validate_connector_route(*fast, bad),
                          "multicast_group"));
        bad.multicast_group = "240.0.0.1";
        CHECK(has_blocker(hft::validate_connector_route(*fast, bad),
                          "multicast_group"));
        bad.multicast_group = "239.1.2";
        CHECK(has_blocker(hft::validate_connector_route(*fast, bad),
                          "multicast_group"));

        bad = good;
        bad.interface_name = "eth=0";
        CHECK(has_blocker(hft::validate_connector_route(*fast, bad),
                          "interface_name"));
    }

    // 11. MT4/MT5 EA bridge is loopback-only and token-env based.
    {
        const auto* mt4 = hft::find_connector("mt4_ea");
        const auto* mt5 = hft::find_connector("mt5_ea");
        CHECK(mt4 != nullptr);
        CHECK(mt5 != nullptr);
        if (mt4 == nullptr || mt5 == nullptr) return 1;

        const hft::ConnectorRoute good = ea_route();
        CHECK(mt4->maturity == hft::ConnectorMaturity::Native);
        CHECK(mt4->provider_connector == "ea");
        const auto mt4_ready = hft::validate_connector_route(*mt4, good);
        CHECK(mt4_ready.ready);
        CHECK(has_deferred(mt4_ready, "ws2_32.dll"));
        CHECK(has_deferred(mt4_ready, "Trades Discovery"));

        const auto mt5_ready = hft::validate_connector_route(*mt5, good);
        CHECK(mt5_ready.ready);
        CHECK(!has_deferred(mt5_ready, "ws2_32.dll"));

        auto bad = good;
        bad.host = "192.168.1.2";
        CHECK(has_blocker(hft::validate_connector_route(*mt4, bad),
                          "loopback"));

        bad = good;
        bad.executor_port = 0;
        CHECK(has_blocker(hft::validate_connector_route(*mt4, bad),
                          "executor_port"));

        bad = good;
        bad.executor_port = bad.port;
        CHECK(has_blocker(hft::validate_connector_route(*mt4, bad),
                          "must differ"));

        bad = good;
        bad.token_env = "actual-token-value";
        CHECK(has_blocker(hft::validate_connector_route(*mt4, bad),
                          "token_env"));

        bad = good;
        bad.magic_base = 999;
        CHECK(has_blocker(hft::validate_connector_route(*mt4, bad),
                          "magic_base"));

        bad = good;
        bad.magic_base = 0;
        CHECK(hft::validate_connector_route(*mt4, bad).ready);

        bad = good;
        bad.host = "localhost";
        CHECK(has_blocker(hft::validate_connector_route(*mt4, bad), "loopback"));

        bad = good;
        bad.host = "[::1]";
        CHECK(has_blocker(hft::validate_connector_route(*mt4, bad), "loopback"));
    }

    // 12. cTrader Open API route validation.
    {
        const auto* ct = hft::find_connector("ctrader_openapi");
        CHECK(ct != nullptr);
        if (ct == nullptr) return 1;

        const hft::ConnectorRoute good = ct_route();
        const auto ready = hft::validate_connector_route(*ct, good);
        CHECK(ready.ready);
        CHECK(has_deferred(ready, "cTrader"));

        auto bad = good;
        bad.tls = false;
        CHECK(has_blocker(hft::validate_connector_route(*ct, bad), "TLS"));

        bad = good;
        bad.tls_version = "TLS11";
        CHECK(has_blocker(hft::validate_connector_route(*ct, bad), "TLS12"));

        bad = good;
        bad.client_secret_env = "client-secret-value";
        CHECK(has_blocker(hft::validate_connector_route(*ct, bad),
                          "client_secret_env"));

        bad = good;
        bad.access_token_env.clear();
        CHECK(has_blocker(hft::validate_connector_route(*ct, bad),
                          "access_token_env"));

        bad = good;
        bad.account = "acct";
        CHECK(has_blocker(hft::validate_connector_route(*ct, bad), "account"));

        bad = good;
        bad.symbol_map.clear();
        CHECK(has_blocker(hft::validate_connector_route(*ct, bad),
                          "symbol_map"));

        bad = good;
        bad.symbol_map = "EURUSD=EUR";
        CHECK(has_blocker(hft::validate_connector_route(*ct, bad),
                          "numeric symbol id"));
    }

    // 13. Native/catalogued/deferred rows cannot render a session template.
    {
        std::string out = "sentinel";
        std::string error;

        const auto* udp = hft::find_connector("udp_feed");
        CHECK(udp != nullptr);
        if (udp != nullptr) {
            CHECK(!hft::render_connector_template(*udp, fix_route(), out,
                                                  &error));
            CHECK(out.empty());
            CHECK(has_text(error, "native connector"));
        }

        out = "sentinel";
        error.clear();
        const auto* active = hft::find_connector("active_financial");
        CHECK(active != nullptr);
        if (active != nullptr) {
            CHECK(!hft::render_connector_template(*active, fix_route(), out,
                                                  &error));
            CHECK(out.empty());
            CHECK(has_text(error, "catalogue-only"));
        }

        out = "sentinel";
        error.clear();
        const auto* remote = hft::find_connector("remote");
        CHECK(remote != nullptr);
        if (remote != nullptr) {
            CHECK(!hft::render_connector_template(*remote, fix_route(), out,
                                                  &error));
            CHECK(out.empty());
            CHECK(has_text(error, "deferred"));
        }

        out = "sentinel";
        error.clear();
        const auto* lmax = hft::find_connector("lmax_fix");
        CHECK(lmax != nullptr);
        if (lmax != nullptr) {
            auto blocked = fix_route();
            blocked.password_env = "MyActualSecret";
            CHECK(!hft::render_connector_template(*lmax, blocked, out,
                                                  &error));
            CHECK(out.empty());
            CHECK(has_text(error, "blocked"));
            CHECK(error.find("MyActualSecret") == std::string::npos);
        }
    }

    // 14. Rendered templates are bounded ASCII starter contracts.
    {
        std::string text;
        std::string error;

        const auto* lmax = hft::find_connector("lmax_fix");
        CHECK(lmax != nullptr);
        if (lmax == nullptr) return 1;
        CHECK(hft::render_connector_template(*lmax, fix_route(), text,
                                                  &error));
        CHECK(!text.empty());
        CHECK(text.size() <= 64u * 1024u);
        CHECK(all_ascii(text));
        CHECK(text.find('\r') == std::string::npos);
        CHECK(text.back() == '\n');
        CHECK(has_text(text, "connector = lmax_fix"));
        CHECK(has_text(text, "protocol = FIX.4.4"));
        CHECK(has_text(text, "host = fix.lmax.example"));
        CHECK(has_text(text, "port = 443"));
        CHECK(has_text(text, "sender_comp_id = CLIENT1"));
        CHECK(has_text(text, "target_comp_id = LMXSERVER"));
        CHECK(has_text(text, "sender_sub_id = QUOTE"));
        CHECK(has_text(text, "password_env = LMAX_FIX_PASSWORD"));
        CHECK(has_text(text, "heart_bt_int = 30"));
        CHECK(has_text(text, "reset_seq_num = 1"));
        CHECK(has_text(text, "tls_version = TLS12"));
        CHECK(!has_text(text, "password ="));
        CHECK(!has_text(text, "volume_in_units"));
        CHECK(text.find("LMAX_FIX_PASSWORD =") == std::string::npos);

        const std::string first = text;
        CHECK(hft::render_connector_template(*lmax, fix_route(), text, &error));
        CHECK(text == first);

        auto cf = fix_route();
        cf.tls = false;
        cf.reset_seq = false;
        cf.volume_in_units = true;
        cf.omit_time_in_force = true;
        cf.omit_handl_inst = true;
        cf.md_update_type_incremental = true;
        CHECK(hft::render_connector_template(*lmax, cf, text, &error));
        CHECK(has_text(text, "transport = tcp"));
        CHECK(!has_text(text, "tls_version"));
        CHECK(has_text(text, "reset_seq_num = 0"));
        CHECK(has_text(text, "volume_in_units = 1"));
        CHECK(has_text(text, "omit_time_in_force = 1"));
        CHECK(has_text(text, "omit_handl_inst = 1"));
        CHECK(has_text(text, "md_update_type_incremental = 1"));

        const auto* binance = hft::find_connector("binance");
        CHECK(binance != nullptr);
        if (binance != nullptr) {
            CHECK(hft::render_connector_template(*binance, crypto_route(),
                                                 text, &error));
            CHECK(has_text(
                text, "rest_url = https://api.binance.com:443/api/v3"));
            CHECK(has_text(
                text, "ws_url = wss://api.binance.com:443/ws"));
            CHECK(has_text(text, "api_key_env = BINANCE_API_KEY"));
            CHECK(has_text(text, "api_secret_env = BINANCE_API_SECRET"));
            CHECK(!has_text(text, "api_key ="));
            CHECK(!has_text(text, "api_secret ="));
        }

        const auto* fast = hft::find_connector("fastmatch_itch");
        CHECK(fast != nullptr);
        if (fast != nullptr) {
            CHECK(hft::render_connector_template(*fast, itch_route(), text,
                                                 &error));
            CHECK(has_text(text, "protocol = ITCH"));
            CHECK(has_text(text, "transport = udp"));
            CHECK(has_text(text, "multicast_group = 239.1.2.3"));
            CHECK(has_text(text, "interface_name = eth0"));
            CHECK(has_text(text, "password_env = FASTMATCH_ITCH_PASSWORD"));
        }

        const auto* mt4 = hft::find_connector("mt4_ea");
        CHECK(mt4 != nullptr);
        if (mt4 != nullptr) {
            CHECK(hft::render_connector_template(*mt4, ea_route(), text,
                                                 &error));
            CHECK(has_text(text, "platform = MT4"));
            CHECK(has_text(text, "bind_host = 127.0.0.1"));
            CHECK(has_text(text, "feeder_port = 20003"));
            CHECK(has_text(text, "executor_port = 21003"));
            CHECK(has_text(text, "auth_token_env = MT4_EA_TOKEN"));
            CHECK(has_text(text, "magic_base = 1000000"));
        }

        const auto* mt5 = hft::find_connector("mt5_ea");
        CHECK(mt5 != nullptr);
        if (mt5 != nullptr) {
            CHECK(hft::render_connector_template(*mt5, ea_route(), text,
                                                 &error));
            CHECK(has_text(text, "platform = MT5"));
        }

        const auto* ct = hft::find_connector("ctrader_openapi");
        CHECK(ct != nullptr);
        if (ct != nullptr) {
            CHECK(hft::render_connector_template(*ct, ct_route(), text,
                                                 &error));
            CHECK(has_text(text, "protocol = Open API (protobuf)"));
            CHECK(has_text(text, "client_secret_env = CTRADER_CLIENT_SECRET"));
            CHECK(has_text(text, "access_token_env = CTRADER_ACCESS_TOKEN"));
            CHECK(has_text(text, "account_id = 12345678"));
            CHECK(has_text(text, "symbol_map = EURUSD=1,XAUUSD=41"));
        }
    }

    // 15. Validation text is bounded ASCII for logs and tooltips.
    {
        const auto* lmax = hft::find_connector("lmax_fix");
        CHECK(lmax != nullptr);
        if (lmax == nullptr) return 1;

        const std::string ready =
            hft::connector_validation_text(
                hft::validate_connector_route(*lmax, fix_route()));
        CHECK(has_text(ready, "READY"));
        CHECK(has_text(ready, "deferred:"));
        CHECK(all_ascii(ready));
        CHECK(ready.size() <= 480);

        auto bad = fix_route();
        bad.host.clear();
        bad.port = 0;
        bad.sender_comp_id.clear();
        bad.target_comp_id.clear();
        bad.username.clear();
        bad.password_env.clear();
        bad.heart_bt_int = 0;
        const std::string blocked =
            hft::connector_validation_text(
                hft::validate_connector_route(*lmax, bad));
        CHECK(has_text(blocked, "BLOCKED"));
        CHECK(has_text(blocked, "missing:"));
        CHECK(all_ascii(blocked));
        CHECK(blocked.size() <= 480);
    }

    std::printf("s25 failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
