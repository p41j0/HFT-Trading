#include "hft/connector_catalogue.hpp"

#include "hft/connection_catalogue.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hft {
namespace {

constexpr std::size_t kMaxTemplateBytes = 64u * 1024u;
constexpr std::size_t kMaxSymbolPairs = 64;
constexpr std::size_t kMaxSymbolSide = 64;
constexpr std::size_t kMaxEnvName = 64;

bool ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string_view trim_view(std::string_view text) noexcept {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && ascii_space(text[begin])) ++begin;
    while (end > begin && ascii_space(text[end - 1])) --end;
    return text.substr(begin, end - begin);
}

std::string trim_copy(std::string_view text) {
    const std::string_view view = trim_view(text);
    return std::string(view);
}

char lower_char(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
    return c;
}

std::string lower_copy(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = lower_char(c);
    return out;
}

bool equal_nocase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (lower_char(a[i]) != lower_char(b[i])) return false;
    return true;
}

bool less_nocase(std::string_view a, std::string_view b) noexcept {
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < n; ++i) {
        const char ca = lower_char(a[i]);
        const char cb = lower_char(b[i]);
        if (ca != cb) return ca < cb;
    }
    return a.size() < b.size();
}

bool ascii_printable(std::string_view text) noexcept {
    for (const char c : text) {
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

// Templates are line oriented; newline is allowed, every other control is not.
bool template_ascii(std::string_view text) noexcept {
    for (const char c : text) {
        if (c == '\n') continue;
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

bool valid_symbol_side(std::string_view side) noexcept {
    if (side.empty() || side.size() > kMaxSymbolSide) return false;
    for (const char c : side) {
        if (c <= 0x20 || c > 0x7E) return false;
        if (c == '=' || c == ',') return false;
    }
    return true;
}

bool valid_symbol_suffix(std::string_view suffix) noexcept {
    if (suffix.empty() || suffix.size() > 16) return false;
    for (const char c : suffix) {
        const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool digit = c >= '0' && c <= '9';
        if (!alpha && !digit && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

bool valid_comp_id(std::string_view text) noexcept {
    if (text.empty() || text.size() > 32) return false;
    for (const char c : text) {
        if (c < 0x21 || c > 0x7E) return false;
        if (c == '=' || c == '|') return false;
    }
    return true;
}

bool valid_logon_text(std::string_view text, std::size_t max) noexcept {
    if (text.empty() || text.size() > max) return false;
    for (const char c : text) {
        if (c < 0x20 || c > 0x7E) return false;
        if (c == '=' || c == '|') return false;
    }
    return true;
}

bool valid_http_path(std::string_view path) noexcept {
    if (path.empty() || path.size() > 128) return false;
    if (path.front() != '/') return false;
    if (path.size() >= 2 && path[0] == '/' && path[1] == '/') return false;
    for (const char c : path) {
        const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool digit = c >= '0' && c <= '9';
        if (!alpha && !digit && c != '/' && c != '-' && c != '_' &&
            c != '.' && c != '~' && c != '%')
            return false;
    }
    return true;
}

bool valid_interface_name(std::string_view text) noexcept {
    if (text.empty() || text.size() > 64) return false;
    for (const char c : text) {
        if (c < 0x20 || c > 0x7E) return false;
        if (c == '|' || c == '=') return false;
    }
    return true;
}

bool valid_magic_base(std::uint32_t magic) noexcept {
    return magic >= 1000000u && magic <= 999999999u;
}

bool ipv4_parts(std::string_view host, unsigned (&parts)[4]) noexcept {
    int index = 0;
    unsigned value = 0;
    bool digits = false;
    for (const char c : host) {
        if (c >= '0' && c <= '9') {
            value = value * 10u + static_cast<unsigned>(c - '0');
            digits = true;
            if (value > 255u || index > 3) return false;
        } else if (c == '.') {
            if (!digits || index > 2) return false;
            parts[index++] = value;
            value = 0;
            digits = false;
        } else {
            return false;
        }
    }
    if (!digits || index != 3) return false;
    parts[index] = value;
    return true;
}

bool loopback_ipv4(std::string_view host) noexcept {
    unsigned parts[4] = {};
    if (!ipv4_parts(host, parts)) return false;
    return parts[0] == 127;
}

bool multicast_ipv4(std::string_view host) noexcept {
    unsigned parts[4] = {};
    if (!ipv4_parts(host, parts)) return false;
    return parts[0] >= 224 && parts[0] <= 239;
}

bool is_digits(std::string_view text) noexcept {
    if (text.empty()) return false;
    for (const char c : text)
        if (c < '0' || c > '9') return false;
    return true;
}

std::string env_prefix(std::string_view id) {
    std::string out;
    out.reserve(id.size() + 1);
    for (const char c : id) {
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out.push_back(c);
        } else if (c >= 'a' && c <= 'z') {
            out.push_back(static_cast<char>(c - 'a' + 'A'));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = "HFT_CONNECTOR";
    } else if (!((out.front() >= 'A' && out.front() <= 'Z') ||
                 out.front() == '_')) {
        out = "HFT_" + out;
    }
    return out;
}

void append_kv(std::string& out, std::string_view key, std::string_view value) {
    out.append(key);
    out.append(" = ");
    out.append(value);
    out.push_back('\n');
}

void append_comment(std::string& out, std::string_view text) {
    out.append("# ");
    out.append(text);
    out.push_back('\n');
}

ConnectorDescriptor make_descriptor(
    const char* id, const char* display, ConnectorProtocol protocol,
    ConnectorFamily family, ConnectorDirection direction,
    ConnectorMaturity maturity, ConnectorSessionKind session,
    std::uint16_t default_port, bool tls_default,
    const char* provider_connector, const char* source_doc,
    const char* notes) {
    ConnectorDescriptor d;
    d.id = id;
    d.display = display;
    d.protocol = protocol;
    d.family = family;
    d.direction = direction;
    d.maturity = maturity;
    d.session = session;
    d.default_port = default_port;
    d.tls_default = tls_default;
    d.provider_connector = provider_connector;
    d.source_doc = source_doc;
    d.notes = notes;
    return d;
}

const std::vector<ConnectorDescriptor>& build_catalogue() {
    static const std::vector<ConnectorDescriptor> rows = [] {
        std::vector<ConnectorDescriptor> out;
        out.reserve(64);
        // Native adapters implemented by this repository.
        out.push_back(make_descriptor(
            "icmarkets_cfix", "IC Markets cFIX (native)",
            ConnectorProtocol::CFix, ConnectorFamily::Fix,
            ConnectorDirection::Both, ConnectorMaturity::Native,
            ConnectorSessionKind::Fix44, 5201, false, "cfix", "",
            "Quote 5201 + trade 5202; XAUUSDs gold routing; password via "
            "CFIXAPI_PASSWORD env or the DPAPI profile store."));
        out.push_back(make_descriptor(
            "ctrader_openapi", "cTrader Open API (native)",
            ConnectorProtocol::CTraderApi, ConnectorFamily::CTrader,
            ConnectorDirection::Both, ConnectorMaturity::Native,
            ConnectorSessionKind::CtOpenApi, 5035, true, "ctrader", "",
            "Protobuf over TLS; client secret and access token are env-only."));
        out.push_back(make_descriptor(
            "ctrader_fix", "cTrader FIX (native)",
            ConnectorProtocol::CTraderFix, ConnectorFamily::Fix,
            ConnectorDirection::Both, ConnectorMaturity::Native,
            ConnectorSessionKind::Fix44, 5201, false, "cfix",
            "ctrader-fix-connector",
            "cFixApi quote + trade conventions; Hedge/Netting and symbol "
            "naming {Name}##{FIXSymbolId} stay terminal-owned."));
        out.push_back(make_descriptor(
            "generic_fix44", "Generic FIX 4.4 order venue (native)",
            ConnectorProtocol::Fix44, ConnectorFamily::Fix,
            ConnectorDirection::Orders, ConnectorMaturity::Native,
            ConnectorSessionKind::Fix44, 0, false, "fix", "",
            "Engine orderfix_* keys; FIXORDER_PASSWORD env; FIX logs redact "
            "554/925. Quote-side certification is venue specific."));
        out.push_back(make_descriptor(
            "hftfeed_fix44", "hftfeed FIX 4.4 L1 quote (native)",
            ConnectorProtocol::Fix44, ConnectorFamily::Fix,
            ConnectorDirection::Quotes, ConnectorMaturity::Native,
            ConnectorSessionKind::Fix44, 9030, false, "hftfeed-fix", "",
            "Top-of-book 35=W snapshots, 64 subscriptions, 50 msg/s; trial "
            "is postponed by the user."));
        out.push_back(make_descriptor(
            "mt5_ea", "MT5 EA bridge (native)",
            ConnectorProtocol::Mt5Ea, ConnectorFamily::Ea,
            ConnectorDirection::Both, ConnectorMaturity::Native,
            ConnectorSessionKind::MetaTraderEa, 21003, false, "ea",
            "mt-ea-connector",
            "connectors/mt5 MqlPriceFeeder + MqlTradeExecutor; loopback only; "
            "EA_AUTH_TOKEN env carries the shared token."));
        out.push_back(make_descriptor(
            "mt4_ea", "MT4 EA bridge (native)",
            ConnectorProtocol::Mt4Ea, ConnectorFamily::Ea,
            ConnectorDirection::Both, ConnectorMaturity::Native,
            ConnectorSessionKind::MetaTraderEa, 21003, false, "ea",
            "mt-ea-connector",
            "connectors/mt4 MqlPriceFeeder + MqlTradeExecutor; loopback only; "
            "WinSock needs Allow DLL imports; Auto fill only; separate port "
            "from mt5_ea."));
        out.push_back(make_descriptor(
            "udp_feed", "UDP market-data feed (native)",
            ConnectorProtocol::Udp, ConnectorFamily::NativeFeed,
            ConnectorDirection::Quotes, ConnectorMaturity::Native,
            ConnectorSessionKind::None, 20002, false, "udp", "",
            "UdpSource; slow_udp_port / fast_udp_* config keys."));
        out.push_back(make_descriptor(
            "dpdk_feed", "DPDK market-data feed (native)",
            ConnectorProtocol::Dpdk, ConnectorFamily::NativeFeed,
            ConnectorDirection::Quotes, ConnectorMaturity::Native,
            ConnectorSessionKind::None, 0, false, "dpdk", "",
            "DpdkSource (Linux); dpdk_eal_args / dpdk_port config keys."));
        out.push_back(make_descriptor(
            "replay_ticks", "TFX tick replay (native)",
            ConnectorProtocol::Replay, ConnectorFamily::Replay,
            ConnectorDirection::Quotes, ConnectorMaturity::Native,
            ConnectorSessionKind::None, 0, false, "replay", "",
            "Replay source; no network session."));

        // WP7 documented venue connectors. FIX templates carry the FIX 4.4
        // family template because the mirror does not publish a version table;
        // the venue must confirm it before certification.
        out.push_back(make_descriptor(
            "24exchange", "24Exchange", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Quotes,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "24exchange-connector",
            "Taker ROE FIX quote session; page marks it deprecated in favour "
            "of RoE. FIX 4.4 family template only; version to confirm."));
        out.push_back(make_descriptor(
            "cboe_fx", "CBOE FX", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Quotes,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "cboe-fix-connector",
            "FIX Bookfeed quotes; the page requires the trading session to "
            "stay disabled. FIX 4.4 family template; version to confirm."));
        out.push_back(make_descriptor(
            "celer", "Celer", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "celer-fix-connector",
            "Taker/Maker FIX mapper, quote + trade. FIX 4.4 family template; "
            "mapper rules are venue specific and not certified."));
        out.push_back(make_descriptor(
            "cfh", "CFH Clearing", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "cfh-fix-connector",
            "CFH FIX RoE, quote + trade; page marks it deprecated in favour "
            "of RoE. FIX 4.4 family template only."));
        out.push_back(make_descriptor(
            "dukascopy", "DukasCopy", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "dukascopy-fix-connector",
            "FIX quote + trade. FIX 4.4 family template; venue fields are not "
            "published in this mirror."));
        out.push_back(make_descriptor(
            "dxfeed", "dxFeed", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Quotes,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "dxfeed-fix-connector",
            "FIX quote connection; page states the trading session must be "
            "disabled. FIX 4.4 family template only."));
        out.push_back(make_descriptor(
            "euronext", "Euronext", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Quotes,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "euronext-fix-connector",
            "FIX quote connection; page states the trading session must be "
            "disabled. FIX 4.4 family template only."));
        out.push_back(make_descriptor(
            "exante", "Exante", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "exante-fix-connector",
            "FIX quote + trade. FIX 4.4 family template only."));
        out.push_back(make_descriptor(
            "flextrade", "FlexTrade", ConnectorProtocol::Fix44,
            ConnectorFamily::Fix, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "flextrade-fix-connector",
            "FIX 4.4 spot, forwards, NDF and swap; quote + trade. Family "
            "template only; venue dialect is not certified."));
        out.push_back(make_descriptor(
            "fortex", "Fortex", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "fortex-fix-connector",
            "Fortex FIX Direct, quote + trade. FIX 4.4 family template only."));
        out.push_back(make_descriptor(
            "fxcm", "FXCM", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "fxcm-fix-connector",
            "FIX quote + trade; the page also lists an account field. FIX 4.4 "
            "family template only."));
        out.push_back(make_descriptor(
            "fxpig", "FxPig", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "fxpig-fix-connector",
            "FIX quote + trade. FIX 4.4 family template only."));
        out.push_back(make_descriptor(
            "gcex", "GCEX", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "gcex-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "gold_i_matrix", "Gold-i Matrix", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "gold-i-matrix-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));

        out.push_back(make_descriptor(
            "integral", "Integral", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "integral-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "lmax_fix", "LMAX FIX", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "lmax-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "maxxtrader", "MaxxTrader", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "maxxtrader-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "ogm", "OGM", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "ogm-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "onezero", "oneZero", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "onezero-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "primexm", "PrimeXM", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "primexm-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "roe", "RoE", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "roe-fix-connector",
            "Title names RoE FIX; the page body is empty in this mirror, so "
            "only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "saxo", "Saxo", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "saxo-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "solidfx", "SolidFX", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "solidfx-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "spotex", "Spotex", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "spotex-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "tradermade", "TraderMade", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "tradermade-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "xenfin", "XenFin", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "xenfin-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));
        out.push_back(make_descriptor(
            "xtrd", "XTRD", ConnectorProtocol::Fix,
            ConnectorFamily::Fix, ConnectorDirection::Unknown,
            ConnectorMaturity::Template, ConnectorSessionKind::Fix44,
            0, false, "", "xtrd-fix-connector",
            "Title names a FIX connector; the WP7 page body is empty in this "
            "mirror, so only the generic FIX 4.4 template is offered."));

        out.push_back(make_descriptor(
            "active_financial", "Activ Financial", ConnectorProtocol::Api,
            ConnectorFamily::Api, ConnectorDirection::Quotes,
            ConnectorMaturity::Catalogued, ConnectorSessionKind::None,
            0, false, "", "active-financial-api-connector",
            "Proprietary Activ Financial protocol; WP7 page has no settings "
            "body in this mirror. No template is asserted."));
        out.push_back(make_descriptor(
            "binance", "Binance", ConnectorProtocol::RestAndWebSocket,
            ConnectorFamily::Api, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::CryptoApi,
            443, true, "", "binance-connector",
            "REST + WebSockets quote/trade; SPOT, MARGIN and COIN-M FUTURES "
            "are venue trade types. Generic TLS API template, not certified."));
        out.push_back(make_descriptor(
            "bitfinex", "Bitfinex", ConnectorProtocol::RestAndWebSocket,
            ConnectorFamily::Api, ConnectorDirection::Both,
            ConnectorMaturity::Template, ConnectorSessionKind::CryptoApi,
            443, true, "", "bitfinex-connector",
            "REST + WebSockets quote/trade. Generic TLS API template; venue "
            "symbols and key permissions are not certified."));
        out.push_back(make_descriptor(
            "fastmatch_itch", "FastMatch ITCH", ConnectorProtocol::Itch,
            ConnectorFamily::Itch, ConnectorDirection::Quotes,
            ConnectorMaturity::Template, ConnectorSessionKind::Itch,
            0, false, "", "fastmatch-itch-connector",
            "FastMatch ITCH quote session over TCP or UDP; login/password and "
            "EUR/USD-style wire symbols. ITCH dialect is venue specific."));
        out.push_back(make_descriptor(
            "lmax_api", "LMAX API", ConnectorProtocol::Api,
            ConnectorFamily::Api, ConnectorDirection::Unknown,
            ConnectorMaturity::Catalogued, ConnectorSessionKind::None,
            0, false, "", "lmax-api-connector",
            "WP7 page body is empty in this mirror. Protocol and endpoints are "
            "not asserted; no offline template."));
        out.push_back(make_descriptor(
            "m4_server", "M4 Server", ConnectorProtocol::M4Server,
            ConnectorFamily::Server, ConnectorDirection::Unknown,
            ConnectorMaturity::Catalogued, ConnectorSessionKind::None,
            0, false, "", "m4-server-connector",
            "WP7 server-side connector; page body is empty in this mirror. "
            "This engine does not implement an M4 server bridge."));
        out.push_back(make_descriptor(
            "m5_server", "M5 Server", ConnectorProtocol::M5Server,
            ConnectorFamily::Server, ConnectorDirection::Unknown,
            ConnectorMaturity::Catalogued, ConnectorSessionKind::None,
            0, false, "", "m5-server-connector",
            "WP7 server-side connector; page body is empty in this mirror. "
            "This engine ships MetaTrader EA bridges (MT5/MT4), not an M5 server plugin."));
        out.push_back(make_descriptor(
            "okx", "OKX", ConnectorProtocol::Api,
            ConnectorFamily::Api, ConnectorDirection::Unknown,
            ConnectorMaturity::Catalogued, ConnectorSessionKind::None,
            0, false, "", "okx-connector",
            "WP7 page body is empty in this mirror. Protocol and endpoints are "
            "not asserted; no offline template."));
        out.push_back(make_descriptor(
            "remote", "Remote relay", ConnectorProtocol::RemoteRelay,
            ConnectorFamily::Remote, ConnectorDirection::Unknown,
            ConnectorMaturity::Deferred, ConnectorSessionKind::None,
            0, false, "", "remote-connector",
            "Intentionally out of scope: relay-based IP masking is not part of "
            "this platform; no template is shipped."));
        out.push_back(make_descriptor(
            "rithmic", "Rithmic", ConnectorProtocol::Api,
            ConnectorFamily::Api, ConnectorDirection::Unknown,
            ConnectorMaturity::Catalogued, ConnectorSessionKind::None,
            0, false, "", "rithmic-connector",
            "WP7 page body is empty in this mirror. Protocol and endpoints are "
            "not asserted; no offline template."));
        out.push_back(make_descriptor(
            "universal", "Universal", ConnectorProtocol::Universal,
            ConnectorFamily::Universal, ConnectorDirection::Unknown,
            ConnectorMaturity::Catalogued, ConnectorSessionKind::None,
            0, false, "", "universal-connector",
            "WP7 page body is empty in this mirror. Protocol and endpoints are "
            "not asserted; no offline template."));
        out.push_back(make_descriptor(
            "universal_fast", "Universal Fast",
            ConnectorProtocol::UniversalFast, ConnectorFamily::Universal,
            ConnectorDirection::Unknown, ConnectorMaturity::Catalogued,
            ConnectorSessionKind::None, 0, false, "",
            "universal-fast-connector",
            "WP7 page body is empty in this mirror. Protocol and endpoints are "
            "not asserted; no offline template."));

        return out;
    }();
    return rows;
}

} // namespace

const char* connector_protocol_name(ConnectorProtocol protocol) noexcept {
    switch (protocol) {
        case ConnectorProtocol::CFix: return "cFIX";
        case ConnectorProtocol::CTraderFix: return "cTrader FIX";
        case ConnectorProtocol::CTraderApi: return "cTrader Open API";
        case ConnectorProtocol::Fix: return "FIX";
        case ConnectorProtocol::Fix44: return "FIX 4.4";
        case ConnectorProtocol::Fix42: return "FIX 4.2";
        case ConnectorProtocol::RestApi: return "REST";
        case ConnectorProtocol::WebSocketApi: return "WebSocket";
        case ConnectorProtocol::RestAndWebSocket: return "REST + WebSocket";
        case ConnectorProtocol::Api: return "API";
        case ConnectorProtocol::Itch: return "ITCH";
        case ConnectorProtocol::Mt5Ea: return "MT5 EA";
        case ConnectorProtocol::Mt4Ea: return "MT4 EA";
        case ConnectorProtocol::M4Server: return "M4 server";
        case ConnectorProtocol::M5Server: return "M5 server";
        case ConnectorProtocol::Udp: return "UDP";
        case ConnectorProtocol::Dpdk: return "DPDK";
        case ConnectorProtocol::Replay: return "Replay";
        case ConnectorProtocol::RemoteRelay: return "Remote relay";
        case ConnectorProtocol::Universal: return "Universal";
        case ConnectorProtocol::UniversalFast: return "Universal Fast";
        case ConnectorProtocol::Unknown: return "Unknown";
    }
    return "Unknown";
}

const char* connector_family_name(ConnectorFamily family) noexcept {
    switch (family) {
        case ConnectorFamily::Fix: return "FIX";
        case ConnectorFamily::CTrader: return "cTrader";
        case ConnectorFamily::Api: return "API";
        case ConnectorFamily::Itch: return "ITCH";
        case ConnectorFamily::Ea: return "EA";
        case ConnectorFamily::Server: return "Server";
        case ConnectorFamily::NativeFeed: return "Native feed";
        case ConnectorFamily::Replay: return "Replay";
        case ConnectorFamily::Remote: return "Remote";
        case ConnectorFamily::Universal: return "Universal";
        case ConnectorFamily::Unknown: return "Unknown";
    }
    return "Unknown";
}

const char* connector_direction_name(ConnectorDirection direction) noexcept {
    switch (direction) {
        case ConnectorDirection::Quotes: return "quotes";
        case ConnectorDirection::Orders: return "orders";
        case ConnectorDirection::Both: return "quotes+orders";
        case ConnectorDirection::Unknown: return "unknown";
    }
    return "unknown";
}

const char* connector_maturity_name(ConnectorMaturity maturity) noexcept {
    switch (maturity) {
        case ConnectorMaturity::Native: return "native";
        case ConnectorMaturity::Template: return "template";
        case ConnectorMaturity::Catalogued: return "catalogued";
        case ConnectorMaturity::Deferred: return "deferred";
    }
    return "catalogued";
}

const char* connector_session_kind_name(ConnectorSessionKind kind) noexcept {
    switch (kind) {
        case ConnectorSessionKind::None: return "none";
        case ConnectorSessionKind::Fix44: return "fix44";
        case ConnectorSessionKind::CryptoApi: return "crypto-api";
        case ConnectorSessionKind::Itch: return "itch";
        case ConnectorSessionKind::MetaTraderEa: return "metatrader-ea";
        case ConnectorSessionKind::CtOpenApi: return "ctrader-openapi";
    }
    return "none";
}

bool parse_connector_protocol(std::string_view text,
                             ConnectorProtocol& out) noexcept {
    if (equal_nocase(text, "cfix")) { out = ConnectorProtocol::CFix; return true; }
    if (equal_nocase(text, "ctrader-fix") || equal_nocase(text, "cfixapi")) {
        out = ConnectorProtocol::CTraderFix;
        return true;
    }
    if (equal_nocase(text, "ctrader-openapi") ||
        equal_nocase(text, "ctrader-open-api")) {
        out = ConnectorProtocol::CTraderApi;
        return true;
    }
    if (equal_nocase(text, "fix")) { out = ConnectorProtocol::Fix; return true; }
    if (equal_nocase(text, "fix44") || equal_nocase(text, "fix4.4") ||
        equal_nocase(text, "fix-4.4")) {
        out = ConnectorProtocol::Fix44;
        return true;
    }
    if (equal_nocase(text, "fix42") || equal_nocase(text, "fix4.2") ||
        equal_nocase(text, "fix-4.2")) {
        out = ConnectorProtocol::Fix42;
        return true;
    }
    if (equal_nocase(text, "rest")) { out = ConnectorProtocol::RestApi; return true; }
    if (equal_nocase(text, "websocket") || equal_nocase(text, "ws")) {
        out = ConnectorProtocol::WebSocketApi;
        return true;
    }
    if (equal_nocase(text, "rest+websocket") ||
        equal_nocase(text, "rest-and-websocket") ||
        equal_nocase(text, "rest+ws")) {
        out = ConnectorProtocol::RestAndWebSocket;
        return true;
    }
    if (equal_nocase(text, "api")) { out = ConnectorProtocol::Api; return true; }
    if (equal_nocase(text, "itch")) { out = ConnectorProtocol::Itch; return true; }
    if (equal_nocase(text, "mt5-ea") || equal_nocase(text, "mt5 ea")) {
        out = ConnectorProtocol::Mt5Ea;
        return true;
    }
    if (equal_nocase(text, "mt4-ea") || equal_nocase(text, "mt4 ea")) {
        out = ConnectorProtocol::Mt4Ea;
        return true;
    }
    if (equal_nocase(text, "m4-server") || equal_nocase(text, "m4 server")) {
        out = ConnectorProtocol::M4Server;
        return true;
    }
    if (equal_nocase(text, "m5-server") || equal_nocase(text, "m5 server")) {
        out = ConnectorProtocol::M5Server;
        return true;
    }
    if (equal_nocase(text, "udp")) { out = ConnectorProtocol::Udp; return true; }
    if (equal_nocase(text, "dpdk")) { out = ConnectorProtocol::Dpdk; return true; }
    if (equal_nocase(text, "replay")) {
        out = ConnectorProtocol::Replay;
        return true;
    }
    if (equal_nocase(text, "remote") || equal_nocase(text, "remote-relay")) {
        out = ConnectorProtocol::RemoteRelay;
        return true;
    }
    if (equal_nocase(text, "universal")) {
        out = ConnectorProtocol::Universal;
        return true;
    }
    if (equal_nocase(text, "universal-fast")) {
        out = ConnectorProtocol::UniversalFast;
        return true;
    }
    if (equal_nocase(text, "unknown")) {
        out = ConnectorProtocol::Unknown;
        return true;
    }
    return false;
}

bool parse_connector_family(std::string_view text,
                           ConnectorFamily& out) noexcept {
    if (equal_nocase(text, "fix")) { out = ConnectorFamily::Fix; return true; }
    if (equal_nocase(text, "ctrader")) {
        out = ConnectorFamily::CTrader;
        return true;
    }
    if (equal_nocase(text, "api")) { out = ConnectorFamily::Api; return true; }
    if (equal_nocase(text, "itch")) { out = ConnectorFamily::Itch; return true; }
    if (equal_nocase(text, "ea")) { out = ConnectorFamily::Ea; return true; }
    if (equal_nocase(text, "server")) {
        out = ConnectorFamily::Server;
        return true;
    }
    if (equal_nocase(text, "native-feed") || equal_nocase(text, "native feed")) {
        out = ConnectorFamily::NativeFeed;
        return true;
    }
    if (equal_nocase(text, "replay")) {
        out = ConnectorFamily::Replay;
        return true;
    }
    if (equal_nocase(text, "remote")) {
        out = ConnectorFamily::Remote;
        return true;
    }
    if (equal_nocase(text, "universal")) {
        out = ConnectorFamily::Universal;
        return true;
    }
    if (equal_nocase(text, "unknown")) {
        out = ConnectorFamily::Unknown;
        return true;
    }
    return false;
}

bool parse_connector_maturity(std::string_view text,
                              ConnectorMaturity& out) noexcept {
    if (equal_nocase(text, "native")) {
        out = ConnectorMaturity::Native;
        return true;
    }
    if (equal_nocase(text, "template")) {
        out = ConnectorMaturity::Template;
        return true;
    }
    if (equal_nocase(text, "catalogued") || equal_nocase(text, "cataloged")) {
        out = ConnectorMaturity::Catalogued;
        return true;
    }
    if (equal_nocase(text, "deferred")) {
        out = ConnectorMaturity::Deferred;
        return true;
    }
    return false;
}

const std::vector<ConnectorDescriptor>& connector_catalogue() noexcept {
    return build_catalogue();
}

const ConnectorDescriptor* find_connector(std::string_view id) noexcept {
    if (id.empty()) return nullptr;
    for (const auto& desc : connector_catalogue()) {
        if (equal_nocase(desc.id, id)) return &desc;
    }
    return nullptr;
}

std::string connector_default_password_env(std::string_view id) {
    return env_prefix(id) + "_PASSWORD";
}

std::string connector_default_api_key_env(std::string_view id) {
    return env_prefix(id) + "_API_KEY";
}

std::string connector_default_api_secret_env(std::string_view id) {
    return env_prefix(id) + "_API_SECRET";
}

std::string connector_default_token_env(std::string_view id) {
    if (id == "mt4_ea" || id == "mt5_ea") return "EA_AUTH_TOKEN";
    return env_prefix(id) + "_TOKEN";
}

bool connector_env_name_valid(std::string_view name) noexcept {
    if (name.empty() || name.size() > kMaxEnvName) return false;
    const char first = name.front();
    if (!((first >= 'A' && first <= 'Z') || first == '_')) return false;
    for (const char c : name) {
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
            continue;
        return false;
    }
    return true;
}

bool connector_loopback_host(std::string_view host) noexcept {
    const std::string value = lower_copy(trim_view(host));
    if (value.empty()) return false;
    return loopback_ipv4(value);
}

std::vector<const ConnectorDescriptor*> connector_view(
    const ConnectorFilter& filter, ConnectorSort sort) {
    std::vector<const ConnectorDescriptor*> out;
    const std::string needle = lower_copy(trim_view(filter.text));

    for (const auto& desc : connector_catalogue()) {
        bool family_ok = false;
        switch (desc.family) {
            case ConnectorFamily::Fix: family_ok = filter.fix; break;
            case ConnectorFamily::CTrader:
                family_ok = filter.ct_trader;
                break;
            case ConnectorFamily::Api:
                family_ok = filter.api;
                break;
            case ConnectorFamily::Itch:
                family_ok = filter.itch;
                break;
            case ConnectorFamily::Ea:
                family_ok = filter.ea;
                break;
            case ConnectorFamily::Server:
                family_ok = filter.server;
                break;
            case ConnectorFamily::NativeFeed:
                family_ok = filter.native_feed;
                break;
            case ConnectorFamily::Replay:
                family_ok = filter.replay;
                break;
            case ConnectorFamily::Remote:
                family_ok = filter.remote;
                break;
            case ConnectorFamily::Universal:
                family_ok = filter.universal;
                break;
            case ConnectorFamily::Unknown:
                family_ok = true;
                break;
        }
        if (!family_ok) continue;

        bool maturity_ok = false;
        switch (desc.maturity) {
            case ConnectorMaturity::Native:
                maturity_ok = filter.native;
                break;
            case ConnectorMaturity::Template:
                maturity_ok = filter.template_ready;
                break;
            case ConnectorMaturity::Catalogued:
                maturity_ok = filter.catalogued;
                break;
            case ConnectorMaturity::Deferred:
                maturity_ok = filter.deferred;
                break;
        }
        if (!maturity_ok) continue;

        if (!needle.empty()) {
            const std::string haystack =
                lower_copy(desc.id + " " + desc.display + " " +
                           connector_protocol_name(desc.protocol) + " " +
                           connector_family_name(desc.family) + " " +
                           connector_direction_name(desc.direction) + " " +
                           desc.source_doc + " " + desc.notes);
            if (haystack.find(needle) == std::string::npos) continue;
        }
        out.push_back(&desc);
    }

    const auto maturity_rank = [](ConnectorMaturity m) noexcept {
        switch (m) {
            case ConnectorMaturity::Native: return 0;
            case ConnectorMaturity::Template: return 1;
            case ConnectorMaturity::Catalogued: return 2;
            case ConnectorMaturity::Deferred: return 3;
        }
        return 4;
    };
    std::stable_sort(
        out.begin(), out.end(),
        [sort, &maturity_rank](const ConnectorDescriptor* a,
                               const ConnectorDescriptor* b) {
            if (sort == ConnectorSort::Maturity) {
                const int ra = maturity_rank(a->maturity);
                const int rb = maturity_rank(b->maturity);
                if (ra != rb) return ra < rb;
                return less_nocase(a->display, b->display);
            }
            if (sort == ConnectorSort::Protocol) {
                const std::string_view pa =
                    connector_protocol_name(a->protocol);
                const std::string_view pb =
                    connector_protocol_name(b->protocol);
                if (!equal_nocase(pa, pb)) return less_nocase(pa, pb);
                return less_nocase(a->display, b->display);
            }
            if (!equal_nocase(a->display, b->display))
                return less_nocase(a->display, b->display);
            return less_nocase(a->id, b->id);
        });
    return out;
}

bool parse_connector_symbol_map(
    std::string_view text,
    std::vector<std::pair<std::string, std::string>>& out,
    std::string* error) {
    out.clear();
    const std::string_view all = trim_view(text);
    if (all.empty()) return true;

    std::size_t at = 0;
    while (at <= all.size()) {
        const std::size_t comma = all.find(',', at);
        const std::string_view part =
            trim_view(comma == std::string_view::npos
                          ? all.substr(at)
                          : all.substr(at, comma - at));
        if (!part.empty()) {
            std::size_t eq = std::string_view::npos;
            for (std::size_t i = 0; i < part.size(); ++i) {
                if (part[i] != '=') continue;
                if (eq != std::string_view::npos) {
                    if (error != nullptr)
                        *error = "pair has more than one '='";
                    out.clear();
                    return false;
                }
                eq = i;
            }
            if (eq == std::string_view::npos) {
                if (error != nullptr)
                    *error = "pair must be FROM=TO";
                out.clear();
                return false;
            }
            const std::string from = trim_copy(part.substr(0, eq));
            const std::string to = trim_copy(part.substr(eq + 1));
            if (!valid_symbol_side(from) || !valid_symbol_side(to)) {
                if (error != nullptr)
                    *error = "side must be 1..64 visible chars without , or =";
                out.clear();
                return false;
            }
            for (const auto& existing : out) {
                if (equal_nocase(existing.first, from)) {
                    if (error != nullptr)
                        *error = "duplicate FROM " + from;
                    out.clear();
                    return false;
                }
            }
            if (out.size() >= kMaxSymbolPairs) {
                if (error != nullptr)
                    *error = "more than 64 pairs";
                out.clear();
                return false;
            }
            out.emplace_back(from, to);
        }
        if (comma == std::string_view::npos) break;
        at = comma + 1;
    }
    if (!ascii_printable(all)) {
        if (error != nullptr) *error = "must be ASCII";
        out.clear();
        return false;
    }
    return true;
}

bool map_connector_symbol(std::string_view symbol_map,
                          std::string_view symbol_suffix,
                          std::string_view symbol, std::string& wire,
                          std::string* error) {
    wire.clear();
    const std::string sym = trim_copy(symbol);
    if (!valid_symbol_side(sym)) {
        if (error != nullptr)
            *error = "symbol is empty, too long or not printable ASCII";
        return false;
    }
    const std::string suffix = trim_copy(symbol_suffix);
    if (!suffix.empty() && !valid_symbol_suffix(suffix)) {
        if (error != nullptr)
            *error = "symbol suffix must be 1..16 chars of A-Z a-z 0-9 . _ -";
        return false;
    }

    std::vector<std::pair<std::string, std::string>> pairs;
    std::string map_error;
    if (!parse_connector_symbol_map(symbol_map, pairs, &map_error)) {
        if (error != nullptr) *error = "symbol_map: " + map_error;
        return false;
    }
    for (const auto& pair : pairs) {
        if (equal_nocase(pair.first, sym)) {
            wire = pair.second;
            return true;
        }
    }
    wire = suffix.empty() ? sym : sym + suffix;
    return true;
}

ConnectorValidation validate_connector_route(const ConnectorDescriptor& desc,
                                             const ConnectorRoute& route) {
    ConnectorValidation v;
    const auto block = [&v](std::string text) {
        v.blockers.push_back(std::move(text));
    };

    if (desc.maturity == ConnectorMaturity::Deferred) {
        block("connector is deliberately deferred; no session template");
        return v;
    }
    if (desc.maturity == ConnectorMaturity::Catalogued) {
        block("catalogue-only connector: this phase has no offline template");
        return v;
    }
    if (desc.session == ConnectorSessionKind::None) {
        if (desc.maturity == ConnectorMaturity::Native) {
            block("native connector has no generated template; use its "
                  "existing engine configuration");
        } else {
            block("no offline session template is defined for this connector");
        }
        return v;
    }

    if (route.host.empty()) {
        block("host is required");
    } else if (!valid_network_host(trim_view(route.host))) {
        block("host is not a valid network host (no scheme, path or port)");
    }
    if (route.port == 0) block("port is required (1..65535)");

    std::vector<std::pair<std::string, std::string>> pairs;
    if (!route.symbol_map.empty()) {
        std::string map_error;
        if (!parse_connector_symbol_map(route.symbol_map, pairs, &map_error))
            block("symbol_map: " + map_error);
    }
    if (!route.symbol_suffix.empty() &&
        !valid_symbol_suffix(trim_view(route.symbol_suffix))) {
        block("symbol_suffix must be 1..16 chars of A-Z a-z 0-9 . _ -");
    }

    switch (desc.session) {
        case ConnectorSessionKind::Fix44:
            if (route.sender_comp_id.empty() ||
                !valid_comp_id(trim_view(route.sender_comp_id)))
                block("sender comp id is required (1..32 printable ASCII)");
            if (route.target_comp_id.empty() ||
                !valid_comp_id(trim_view(route.target_comp_id)))
                block("target comp id is required (1..32 printable ASCII)");
            if (!route.sender_sub_id.empty() &&
                !valid_comp_id(trim_view(route.sender_sub_id)))
                block("sender sub id is invalid");
            if (!route.target_sub_id.empty() &&
                !valid_comp_id(trim_view(route.target_sub_id)))
                block("target sub id is invalid");
            if (!valid_logon_text(trim_view(route.username), 64))
                block("username/logon reference (553) must be 1..64 "
                      "printable ASCII");
            if (!route.account.empty() &&
                !valid_logon_text(trim_view(route.account), 64))
                block("account must be 1..64 printable ASCII");
            if (route.heart_bt_int < 5 || route.heart_bt_int > 60)
                block("heart_bt_int must be 5..60 seconds");
            if (!connector_env_name_valid(route.password_env))
                block("password_env must be an environment NAME "
                      "(A-Z, 0-9, _), never a password value");
            if (route.tls && route.tls_version != "TLS12")
                block("TLS12 is the only supported tls_version in this build");
            break;
        case ConnectorSessionKind::CryptoApi:
            if (!route.tls) block("API sessions require TLS (TLS12)");
            if (route.tls_version != "TLS12")
                block("TLS12 is the only supported tls_version in this build");
            if (!connector_env_name_valid(route.api_key_env))
                block("api_key_env must be an environment NAME (A-Z, 0-9, _), "
                      "never an API key value");
            if (!connector_env_name_valid(route.api_secret_env))
                block("api_secret_env must be an environment NAME (A-Z, 0-9, "
                      "_), never an API secret value");
            if (!valid_http_path(route.rest_path))
                block("rest_path must start with '/' and use URL path chars");
            if (!valid_http_path(route.ws_path))
                block("ws_path must start with '/' and use URL path chars");
            break;
        case ConnectorSessionKind::Itch:
            if (route.tls)
                block("ITCH template is raw TCP/UDP; TLS must stay off");
            if (!valid_logon_text(trim_view(route.username), 64))
                block("ITCH login is required (1..64 printable ASCII)");
            if (!connector_env_name_valid(route.password_env))
                block("password_env must be an environment NAME "
                      "(A-Z, 0-9, _), never a password value");
            if (!route.multicast_group.empty() &&
                !multicast_ipv4(trim_view(route.multicast_group)))
                block("multicast_group must be IPv4 224.0.0.0/4");
            if (!route.udp && !route.multicast_group.empty())
                block("multicast_group requires UDP transport");
            if (!route.interface_name.empty() &&
                !valid_interface_name(trim_view(route.interface_name)))
                block("interface_name is invalid");
            break;
        case ConnectorSessionKind::MetaTraderEa:
            if (!connector_loopback_host(route.host))
                block("EA bridge must bind a loopback host "
                      "(127.x.x.x IPv4 literal)");
            if (!connector_env_name_valid(route.token_env))
                block("token_env must be an environment NAME (A-Z, 0-9, _), "
                      "never a token value");
            if (route.executor_port == 0)
                block("executor_port is required (1..65535)");
            if (route.port != 0 && route.executor_port == route.port)
                block("feeder and executor ports must differ");
            if (route.magic_base != 0 && !valid_magic_base(route.magic_base))
                block("magic_base must be 1000000..999999999 or 0");
            break;
        case ConnectorSessionKind::CtOpenApi:
            if (!route.tls)
                block("cTrader Open API requires TLS (TLS12)");
            if (route.tls_version != "TLS12")
                block("TLS12 is the only supported tls_version in this build");
            if (!connector_env_name_valid(route.client_secret_env))
                block("client_secret_env must be an environment NAME, never a "
                      "client secret value");
            if (!connector_env_name_valid(route.access_token_env))
                block("access_token_env must be an environment NAME, never a "
                      "token value");
            if (!is_digits(trim_view(route.account)))
                block("account must be a decimal ctidTraderAccountId");
            if (route.symbol_map.empty())
                block("symbol_map is required (SYMBOL=NUMERIC_ID)");
            for (const auto& pair : pairs) {
                if (!is_digits(pair.second)) {
                    block("symbol_map target must be a numeric symbol id: " +
                          pair.first);
                    break;
                }
            }
            break;
        case ConnectorSessionKind::None:
            break;
    }

    if (desc.session == ConnectorSessionKind::Fix44) {
        v.deferred.emplace_back(
            "venue FIX version, logon fields, quote/trade certification and "
            "Trades Discovery are not run offline");
        if (!route.tls)
            v.deferred.emplace_back(
                "plain TCP selected; confirm the venue permits it");
    } else if (desc.session == ConnectorSessionKind::CryptoApi) {
        v.deferred.emplace_back(
            "REST/WebSocket subscription and API-key permissions are not "
            "exercised offline");
    } else if (desc.session == ConnectorSessionKind::Itch) {
        v.deferred.emplace_back(
            "venue ITCH dialect, multicast join and session login are not "
            "exercised offline");
    } else if (desc.session == ConnectorSessionKind::MetaTraderEa) {
        v.deferred.emplace_back(
            "MT4/MT5 terminal attach, live fills and Trades Discovery are "
            "not run offline");
        if (desc.protocol == ConnectorProtocol::Mt4Ea)
            v.deferred.emplace_back(
                "MT4 EA uses Windows ws2_32.dll imports and needs Allow DLL "
                "imports; the MQL4 source is compile-verified, not live-tested");
    } else if (desc.session == ConnectorSessionKind::CtOpenApi) {
        v.deferred.emplace_back(
            "cTrader TLS logon, account/symbol discovery and live quotes are "
            "not exercised offline");
    }

    v.ready = v.blockers.empty();
    return v;
}

namespace {

std::string join_items(const std::vector<std::string>& items, std::size_t max) {
    std::string out;
    for (const auto& item : items) {
        const std::size_t extra = out.empty() ? item.size() : item.size() + 2;
        if (out.size() + extra > max) break;
        if (!out.empty()) out += "; ";
        out += item;
    }
    return out;
}

} // namespace

bool render_connector_template(const ConnectorDescriptor& desc,
                               const ConnectorRoute& route,
                               std::string& out,
                               std::string* error) {
    out.clear();
    const ConnectorValidation validation =
        validate_connector_route(desc, route);
    if (!validation.ready) {
        if (error != nullptr)
            *error = "template blocked: " +
                     join_items(validation.blockers, 240);
        return false;
    }

    std::string text;
    text.reserve(1024);
    append_comment(text, "HFT Platform S25 offline connector template");
    append_comment(text, "connector " + desc.id + " (" + desc.display + ")");
    append_comment(text, "maturity " +
                              std::string(connector_maturity_name(
                                  desc.maturity)) +
                              "; this text is not live certification");
    append_comment(text, "No password, API key, token or secret value is "
                         "written below.");
    text.push_back('\n');

    if (desc.session == ConnectorSessionKind::Fix44) {
        append_kv(text, "connector", desc.id);
        append_kv(text, "protocol", "FIX.4.4");
        append_kv(text, "direction", connector_direction_name(desc.direction));
        append_kv(text, "transport", route.tls ? "tls" : "tcp");
        if (route.tls) append_kv(text, "tls_version", route.tls_version);
        append_kv(text, "host", trim_copy(route.host));
        append_kv(text, "port", std::to_string(route.port));
        append_kv(text, "sender_comp_id", trim_copy(route.sender_comp_id));
        append_kv(text, "target_comp_id", trim_copy(route.target_comp_id));
        if (!route.sender_sub_id.empty())
            append_kv(text, "sender_sub_id", trim_copy(route.sender_sub_id));
        if (!route.target_sub_id.empty())
            append_kv(text, "target_sub_id", trim_copy(route.target_sub_id));
        if (!route.username.empty())
            append_kv(text, "username_553", trim_copy(route.username));
        if (!route.account.empty())
            append_kv(text, "account", trim_copy(route.account));
        append_kv(text, "heart_bt_int", std::to_string(route.heart_bt_int));
        append_kv(text, "reset_seq_num", route.reset_seq ? "1" : "0");
        append_kv(text, "password_env", route.password_env);
        if (!route.symbol_suffix.empty())
            append_kv(text, "symbol_suffix", trim_copy(route.symbol_suffix));
        if (!route.symbol_map.empty())
            append_kv(text, "symbol_map", trim_copy(route.symbol_map));
        if (route.volume_in_units) append_kv(text, "volume_in_units", "1");
        if (route.omit_time_in_force)
            append_kv(text, "omit_time_in_force", "1");
        if (route.omit_handl_inst)
            append_kv(text, "omit_handl_inst", "1");
        if (route.md_update_type_incremental)
            append_kv(text, "md_update_type_incremental", "1");
        text.push_back('\n');
        append_comment(text, "Resolve the password from the named env var at "
                             "connect time; never commit it.");
    } else if (desc.session == ConnectorSessionKind::CryptoApi) {
        const std::string host = trim_copy(route.host);
        const std::string port = std::to_string(route.port);
        append_kv(text, "connector", desc.id);
        append_kv(text, "family", "crypto-api");
        append_kv(text, "direction", connector_direction_name(desc.direction));
        append_kv(text, "transport", "tls");
        append_kv(text, "tls_version", route.tls_version);
        append_kv(text, "host", host);
        append_kv(text, "port", port);
        append_kv(text, "rest_url",
                  "https://" + host + ":" + port +
                      trim_copy(route.rest_path));
        append_kv(text, "ws_url",
                  "wss://" + host + ":" + port +
                      trim_copy(route.ws_path));
        append_kv(text, "api_key_env", route.api_key_env);
        append_kv(text, "api_secret_env", route.api_secret_env);
        if (!route.symbol_suffix.empty())
            append_kv(text, "symbol_suffix", trim_copy(route.symbol_suffix));
        if (!route.symbol_map.empty())
            append_kv(text, "symbol_map", trim_copy(route.symbol_map));
        text.push_back('\n');
        append_comment(text, "Venue stream names and key permissions must be "
                             "certified with a live account; this template "
                             "only fixes routing and symbol naming.");
    } else if (desc.session == ConnectorSessionKind::Itch) {
        append_kv(text, "connector", desc.id);
        append_kv(text, "protocol", "ITCH");
        append_kv(text, "transport", route.udp ? "udp" : "tcp");
        append_kv(text, "host", trim_copy(route.host));
        append_kv(text, "port", std::to_string(route.port));
        append_kv(text, "username", trim_copy(route.username));
        append_kv(text, "password_env", route.password_env);
        if (!route.multicast_group.empty())
            append_kv(text, "multicast_group",
                      trim_copy(route.multicast_group));
        if (!route.interface_name.empty())
            append_kv(text, "interface_name",
                      trim_copy(route.interface_name));
        if (!route.symbol_suffix.empty())
            append_kv(text, "symbol_suffix", trim_copy(route.symbol_suffix));
        if (!route.symbol_map.empty())
            append_kv(text, "symbol_map", trim_copy(route.symbol_map));
        text.push_back('\n');
        append_comment(text, "The venue ITCH dialect is not bundled; wire "
                             "symbols follow the venue specification.");
    } else if (desc.session == ConnectorSessionKind::MetaTraderEa) {
        const bool mt4 = desc.protocol == ConnectorProtocol::Mt4Ea;
        append_kv(text, "connector", desc.id);
        append_kv(text, "platform", mt4 ? "MT4" : "MT5");
        append_kv(text, "transport", "tcp-loopback");
        append_kv(text, "bind_host", trim_copy(route.host));
        append_kv(text, "feeder_port", std::to_string(route.port));
        append_kv(text, "executor_port", std::to_string(route.executor_port));
        append_kv(text, "auth_token_env", route.token_env);
        if (!route.symbol_suffix.empty())
            append_kv(text, "symbol_suffix", trim_copy(route.symbol_suffix));
        if (!route.symbol_map.empty())
            append_kv(text, "symbol_map", trim_copy(route.symbol_map));
        if (route.magic_base != 0)
            append_kv(text, "magic_base", std::to_string(route.magic_base));
        text.push_back('\n');
        append_comment(text, "Attach the feeder/executor EA inside the terminal; "
                             "the shared token is resolved from auth_token_env.");
        if (mt4)
            append_comment(text, "MT4 EA: enable Allow DLL imports (ws2_32); "
                                 "the EA is compile-verified, not live-certified.");
    } else if (desc.session == ConnectorSessionKind::CtOpenApi) {
        const std::string host = trim_copy(route.host);
        const std::string port = std::to_string(route.port);
        append_kv(text, "connector", desc.id);
        append_kv(text, "protocol", "Open API (protobuf)");
        append_kv(text, "transport", "tls");
        append_kv(text, "tls_version", route.tls_version);
        append_kv(text, "host", host);
        append_kv(text, "port", port);
        append_kv(text, "client_secret_env", route.client_secret_env);
        append_kv(text, "access_token_env", route.access_token_env);
        append_kv(text, "account_id", trim_copy(route.account));
        append_kv(text, "symbol_map", trim_copy(route.symbol_map));
        if (!route.symbol_suffix.empty())
            append_kv(text, "symbol_suffix", trim_copy(route.symbol_suffix));
        text.push_back('\n');
        append_comment(text, "client_secret_env and access_token_env are names; the "
                             "values stay outside the repository.");
    }

    if (text.size() > kMaxTemplateBytes) {
        if (error != nullptr)
            *error = "template exceeds the 64 KiB cap";
        return false;
    }
    if (!template_ascii(text) || text.find('\r') != std::string::npos) {
        if (error != nullptr)
            *error = "template is not clean ASCII";
        return false;
    }
    out = std::move(text);
    return true;
}

std::string connector_validation_text(const ConnectorValidation& validation) {
    std::string text;
    text.reserve(320);
    text += validation.ready ? "READY" : "BLOCKED";
    if (validation.ready)
        text += " | offline template complete";
    if (!validation.blockers.empty()) {
        text += " | missing: ";
        text += join_items(validation.blockers, 220);
    }
    if (!validation.deferred.empty()) {
        text += " | deferred: ";
        text += join_items(validation.deferred, 180);
    }
    if (text.size() > 480) text.resize(480);
    for (char& c : text)
        if (c < 0x20 || c > 0x7E) c = ' ';
    return text;
}

} // namespace hft
