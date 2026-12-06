#include "hft/connection_catalogue.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#endif

namespace hft {
namespace {

constexpr std::size_t kServerMax = 96;
constexpr std::size_t kHostMax = 255;
constexpr std::size_t kSourceMax = 64;
constexpr std::size_t kNoteMax = 160;
constexpr std::size_t kLineMax = 1024;
constexpr std::size_t kScanMinToken = 3;

using Path = std::filesystem::path;

void set_error(std::string* error, std::string_view text) {
    if (error != nullptr) *error = std::string(text);
}

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '\f' || c == '\v';
}

char lower_char(char c) {
    return static_cast<char>(
        std::tolower(static_cast<unsigned char>(c)));
}

std::string lower_copy(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = lower_char(c);
    return out;
}

std::string trim_copy(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && is_space(text[begin])) ++begin;
    while (end > begin && is_space(text[end - 1])) --end;
    return std::string(text.substr(begin, end - begin));
}

bool ieq(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (lower_char(a[i]) != lower_char(b[i])) return false;
    }
    return true;
}

bool iless(std::string_view a, std::string_view b) {
    const std::size_t n = (a.size() < b.size()) ? a.size() : b.size();
    for (std::size_t i = 0; i < n; ++i) {
        const char la = lower_char(a[i]);
        const char lb = lower_char(b[i]);
        if (la != lb) return la < lb;
    }
    return a.size() < b.size();
}

bool contains_ci(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool same = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (lower_char(hay[i + j]) != lower_char(needle[j])) {
                same = false;
                break;
            }
        }
        if (same) return true;
    }
    return false;
}

bool is_ascii_printable(unsigned char c) {
    return c >= 0x20 && c <= 0x7E;
}

std::string sanitize_field(std::string_view text, std::size_t cap) {
    std::string out;
    out.reserve(text.size() < cap ? text.size() : cap);
    for (const unsigned char c : text) {
        if (out.size() >= cap) break;
        if (c == '|') {
            out.push_back('/');
        } else if (c < 0x20 || c == 0x7F) {
            out.push_back(' ');
        } else if (c > 0x7E) {
            out.push_back('?');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string leaf_name(const std::string& path) {
    std::error_code ec;
    const Path p(path);
    std::string leaf = p.filename().string();
    if (leaf.empty()) leaf = path;
    std::string out;
    out.reserve(leaf.size());
    for (const unsigned char c : leaf) {
        if (out.size() >= 128) break;
        out.push_back((c < 0x20 || c > 0x7E) ? '?' : static_cast<char>(c));
    }
    return out;
}

bool secret_looking_leaf(std::string_view leaf) {
    const std::string key = lower_copy(leaf);
    static const char* kWords[] = {
        "account", "login", "password", "passwd", "secret",
        "token", "credential", "apikey", "api_key", "private_key"};
    for (const char* word : kWords) {
        if (key.find(word) != std::string::npos) return true;
    }
    return false;
}

bool known_extension(std::string_view leaf) {
    const std::size_t dot = leaf.find_last_of('.');
    if (dot == std::string_view::npos) return true;
    if (leaf.find('/', dot) != std::string_view::npos ||
        leaf.find('\\', dot) != std::string_view::npos)
        return true;
    const std::string ext = lower_copy(leaf.substr(dot));
    return ext == ".dat" || ext == ".ini" || ext == ".txt" ||
           ext == ".lst" || ext == ".list" || ext == ".csv" ||
           ext == ".cfg" || ext == ".srv";
}

bool parse_uint(std::string_view text, unsigned long& out) {
    if (text.empty() || text.size() > 10) return false;
    unsigned long value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10UL + static_cast<unsigned long>(c - '0');
    }
    out = value;
    return true;
}

bool parse_bool_word(std::string_view raw, bool& out) {
    std::string text = lower_copy(trim_copy(raw));
    if ((text.size() >= 2) &&
        ((text.front() == '"' && text.back() == '"') ||
         (text.front() == '\'' && text.back() == '\''))) {
        text = text.substr(1, text.size() - 2);
    }
    if (text == "1" || text == "true" || text == "yes" ||
        text == "on" || text == "enabled" || text == "allow" ||
        text == "allowed") {
        out = true;
        return true;
    }
    if (text == "0" || text == "false" || text == "no" ||
        text == "off" || text == "disabled" || text == "deny" ||
        text == "denied") {
        out = false;
        return true;
    }
    return false;
}

std::string unquote(std::string_view raw) {
    std::string text = trim_copy(raw);
    if (text.size() >= 2) {
        const char first = text.front();
        const char last = text.back();
        if ((first == '"' && last == '"') ||
            (first == '\'' && last == '\'')) {
            text = text.substr(1, text.size() - 2);
            text = trim_copy(text);
        }
    }
    return text;
}

std::string strip_comment(std::string_view text, char marker) {
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '"') quoted = !quoted;
        if (!quoted && c == marker &&
            (i == 0 || is_space(text[i - 1]))) {
            return trim_copy(text.substr(0, i));
        }
    }
    return trim_copy(text);
}

bool host_shaped(std::string_view host) {
    if (!valid_network_host(host)) return false;
    if (host.find('.') != std::string_view::npos) return true;
    return ieq(host, "localhost");
}

std::string strip_value_punctuation(std::string_view raw) {
    std::size_t begin = 0;
    std::size_t end = raw.size();
    const auto is_wrap = [](char c) {
        switch (c) {
            case '"': case '\'': case '`': case '(': case ')':
            case '[': case ']': case '{': case '}': case '<':
            case '>': case ',': case ';':
                return true;
            default:
                return false;
        }
    };
    while (begin < end && is_wrap(raw[begin])) ++begin;
    while (end > begin && is_wrap(raw[end - 1])) --end;
    return std::string(raw.substr(begin, end - begin));
}

bool hex_looking(std::string_view text) {
    if (text.size() < 32) return false;
    for (const char c : text) {
        const bool ok = (c >= '0' && c <= '9') ||
                        (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

bool label_shaped(std::string_view text) {
    if (text.size() < 4 || text.size() > 64) return false;
    if (!std::isalnum(static_cast<unsigned char>(text.front()))) return false;
    bool has_alpha = false;
    bool has_sep = false;
    for (const char c : text) {
        if (std::isalpha(static_cast<unsigned char>(c))) {
            has_alpha = true;
        } else if (c == '-' || c == '_') {
            has_sep = true;
        } else if (!std::isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    if (!has_alpha) return false;
    if (has_sep) return true;
    const std::string key = lower_copy(text);
    static const char* kSuffix[] = {
        "demo", "live", "real", "ecn", "server", "trade", "exchange"};
    for (const char* suffix : kSuffix) {
        const std::size_t n = std::strlen(suffix);
        if (key.size() > n && key.compare(key.size() - n, n, suffix) == 0)
            return true;
    }
    return false;
}

bool secret_token(std::string_view value) {
    if (value.find('@') != std::string_view::npos) return true;
    const std::string key = lower_copy(value);
    static const char* kWords[] = {
        "password", "passwd", "secret", "token", "login",
        "account", "credential", "apikey", "api_key", "private_key"};
    for (const char* word : kWords) {
        if (key.find(word) != std::string::npos) return true;
    }
    return false;
}

void add_entry(ServerScan& out, std::string server, std::string host,
               std::uint16_t port, bool trade, std::string_view note) {
    server = sanitize_field(server, kServerMax);
    host = sanitize_field(host, kHostMax);
    if (server.empty() && host.empty()) return;
    if (!host.empty() && !valid_network_host(host)) return;
    if (server.empty()) server = host;
    const std::string key = catalogue_key(server, host, port);
    for (auto& existing : out.servers) {
        if (catalogue_key(existing.server, existing.host, existing.port) ==
            key) {
            if (existing.host.empty() && !host.empty()) {
                existing.host = host;
                existing.port = port;
            }
            existing.trade_discovery = existing.trade_discovery || trade;
            if (!note.empty() && existing.note.empty())
                existing.note = std::string(note);
            return;
        }
    }
    if (out.servers.size() >= kCatalogueMaxEntries) {
        out.truncated = true;
        return;
    }
    DiscoveredServer entry;
    entry.server = std::move(server);
    entry.host = std::move(host);
    entry.port = port;
    entry.kind = out.kind;
    entry.trade_discovery = trade;
    entry.note = std::string(note);
    out.servers.push_back(std::move(entry));
}

// One INI value. A value can carry an optional :port suffix.
void add_value(ServerScan& out, std::string_view raw,
               std::string_view explicit_host, std::uint16_t explicit_port,
               bool trade, std::string_view source, std::string_view note) {
    (void)source;
    std::string value = strip_value_punctuation(trim_copy(raw));
    if (value.empty()) return;
    if (secret_token(value)) return;
    if (value.find('@') != std::string::npos) return;
    if (value.find("://") != std::string::npos) return;
    std::uint16_t port = explicit_port;
    const std::size_t colon = value.find(':');
    if (colon != std::string::npos) {
        unsigned long number = 0;
        if (!parse_uint(std::string_view(value).substr(colon + 1), number) ||
            number == 0 || number > 65535UL) {
            return;
        }
        port = static_cast<std::uint16_t>(number);
        value.resize(colon);
    }
    if (!valid_network_host(value)) return;
    const bool route = host_shaped(value);
    std::string host = route ? value : std::string(explicit_host);
    if (!host.empty() && !valid_network_host(host)) host.clear();
    if (host.empty()) port = 0;
    add_entry(out, value, host, port, trade, note);
}

struct IniSection {
    std::string name;
    std::vector<std::string> labels;
    std::vector<std::string> hosts;
    std::string port_text;
    bool trade = false;
    // MT4 writes Trade0=/Trade1= per entry, so the hint can differ inside one
    // section. Index-aligned with labels; `trade` stays the section default.
    std::vector<bool> trade_by_index;
    std::vector<std::size_t> trade_index;
};

void split_csv(std::string_view text, std::vector<std::string>& out) {
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t comma = text.find(',', at);
        const std::size_t end =
            comma == std::string_view::npos ? text.size() : comma;
        if (out.size() >= kCatalogueMaxEntries) break;
        std::string item = unquote(text.substr(at, end - at));
        if (!item.empty()) out.push_back(std::move(item));
        if (comma == std::string_view::npos) break;
        at = comma + 1;
    }
}

bool generic_section_name(std::string_view name) {
    const std::string key = lower_copy(name);
    static const char* kWords[] = {
        "server", "servers", "general", "common", "config", "configuration",
        "options", "settings", "mt5", "mt4", "terminal", "connections",
        "profile"};
    for (const char* word : kWords) {
        if (key == word) return true;
    }
    return false;
}


void split_host_port(std::string_view value, std::uint16_t fallback,
                     std::string& host, std::uint16_t& port) {
    host.assign(value.data(), value.size());
    port = fallback;
    const std::size_t colon = value.find(':');
    if (colon == std::string_view::npos) return;
    unsigned long number = 0;
    if (!parse_uint(value.substr(colon + 1), number) ||
        number == 0 || number > 65535UL) {
        return;
    }
    host.assign(value.data(), colon);
    port = static_cast<std::uint16_t>(number);
}

void flush_ini_section(ServerScan& out, IniSection& section,
                       std::string_view source) {
    std::vector<std::string> labels = std::move(section.labels);
    std::vector<std::string> hosts = std::move(section.hosts);
    const bool trade = section.trade;
    // Move the per-index hints before the section is reset, or they are lost.
    const std::vector<std::size_t> trade_index =
        std::move(section.trade_index);
    const std::vector<bool> trade_by_index =
        std::move(section.trade_by_index);
    const std::string section_name = section.name;
    std::uint16_t base_port = 0;
    unsigned long port_number = 0;
    const std::string port_text = trim_copy(section.port_text);
    if (parse_uint(port_text, port_number) && port_number <= 65535UL)
        base_port = static_cast<std::uint16_t>(port_number);

    section = IniSection{};
    if (labels.empty()) {
        if (!section_name.empty() && !generic_section_name(section_name) &&
            (label_shaped(section_name) || host_shaped(section_name))) {
            labels.push_back(section_name);
        } else if (!hosts.empty()) {
            labels.push_back(hosts.front());
        }
    }
    if (labels.empty()) return;

    // Per-index MT4 hints override the section default for that entry only.
    // Tri-state: -1 = no per-entry key, so the section default still applies.
    constexpr std::size_t kMaxPerIndex = 512;
    int per_index[kMaxPerIndex];
    for (std::size_t i = 0; i < kMaxPerIndex; ++i) per_index[i] = -1;
    for (std::size_t k = 0;
         k < trade_index.size() && k < trade_by_index.size(); ++k) {
        const std::size_t idx = trade_index[k];
        if (idx < kMaxPerIndex) per_index[idx] = trade_by_index[k] ? 1 : 0;
    }
    const auto trade_for = [&](std::size_t i) {
        if (i < kMaxPerIndex && per_index[i] >= 0) return per_index[i] != 0;
        return trade;
    };

    for (std::size_t i = 0; i < labels.size(); ++i) {
        std::string host;
        std::uint16_t port = base_port;
        if (hosts.size() == 1) {
            split_host_port(hosts.front(), base_port, host, port);
        } else if (i < hosts.size()) {
            split_host_port(hosts[i], base_port, host, port);
        }
        const bool t = trade_for(i);
        const std::string note = "ini; trade-discovery flag";
        add_value(out, labels[i], host, port, t, source, note);
    }

    for (std::size_t i = labels.size(); i < hosts.size(); ++i) {
        std::string host;
        std::uint16_t port = base_port;
        split_host_port(hosts[i], base_port, host, port);
        const bool t = trade_for(i);
        const std::string note = "ini; trade-discovery flag";
        add_value(out, host, "", port, t, source, note);
    }
}

bool parse_ini_text(std::string_view text, std::string_view source,
                    ServerScan& out) {
    IniSection section;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t nl = text.find('\n', at);
        const std::size_t end =
            nl == std::string_view::npos ? text.size() : nl;
        std::string line = trim_copy(text.substr(at, end - at));
        if (nl == std::string_view::npos) {
            at = text.size() + 1;
        } else {
            at = nl + 1;
        }
        if (line.empty() || line.front() == ';' || line.front() == '#')
            continue;
        if (line.front() == '[') {
            const std::size_t close = line.find(']');
            if (close == std::string::npos) continue;
            flush_ini_section(out, section, source);
            section.name = unquote(
                std::string_view(line).substr(1, close - 1));
            continue;
        }
        line = strip_comment(line, ';');
        line = strip_comment(line, '#');
        if (line.empty()) continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key =
            lower_copy(trim_copy(std::string_view(line).substr(0, eq)));
        // MT4's servers.ini names its entries Server0=, Server1=, Address0=...
        // The digit suffix is the entry index, so it is captured (not just
        // dropped) to bind Trade0/Trade1 to the matching label.
        std::size_t key_index = 0;
        bool has_index = false;
        {
            std::size_t digits = key.size();
            while (digits > 0 && key[digits - 1] >= '0' &&
                   key[digits - 1] <= '9')
                --digits;
            if (digits > 0 && digits < key.size()) {
                has_index = true;
                const std::string suffix = key.substr(digits);
                if (suffix.size() <= 4)
                    key_index =
                        static_cast<std::size_t>(std::strtoul(
                            suffix.c_str(), nullptr, 10));
                key.resize(digits);
            }
        }
        const std::string value = unquote(
            std::string_view(line).substr(eq + 1));
        if (value.empty()) continue;
        if (key == "server" || key == "server_name" || key == "label" ||
            key == "label_name" || key == "name") {
            section.labels.push_back(value);
        } else if (key == "servers" || key == "server_list") {
            split_csv(value, section.labels);
        } else if (key == "host" || key == "hostname" ||
                   key == "address" || key == "ip" ||
                   key == "server_host") {
            split_csv(value, section.hosts);
        } else if (key == "port" || key == "server_port") {
            section.port_text = value;
        } else if (key == "trade" || key == "trade_allowed" ||
                   key == "trade_discovery" || key == "trade_enabled") {
            bool flag = false;
            if (parse_bool_word(value, flag)) {
                if (has_index) {
                    section.trade_index.push_back(key_index);
                    section.trade_by_index.push_back(flag);
                } else if (flag) {
                    section.trade = true;
                }
            }
        }
    }
    flush_ini_section(out, section, source);
    return !out.servers.empty();
}

std::string decode_utf16le(std::string_view bytes, std::size_t& printable) {
    std::string out;
    out.reserve(bytes.size() / 2 + 1);
    printable = 0;
    std::size_t at = 0;
    if (bytes.size() >= 2 &&
        static_cast<unsigned char>(bytes[0]) == 0xFF &&
        static_cast<unsigned char>(bytes[1]) == 0xFE) {
        at = 2;
    }
    for (; at + 1 < bytes.size(); at += 2) {
        const unsigned char lo = static_cast<unsigned char>(bytes[at]);
        const unsigned char hi = static_cast<unsigned char>(bytes[at + 1]);
        if (hi == 0 && is_ascii_printable(lo)) {
            out.push_back(static_cast<char>(lo));
            ++printable;
        } else {
            out.push_back('\n');
        }
    }
    return out;
}

std::string extract_ascii(std::string_view data) {
    std::string out;
    std::string run;
    for (const unsigned char c : data) {
        if (is_ascii_printable(c) && !is_space(static_cast<char>(c))) {
            run.push_back(static_cast<char>(c));
        } else {
            if (run.size() >= kScanMinToken) {
                if (!out.empty()) out.push_back('\n');
                out += run;
            }
            run.clear();
        }
    }
    if (run.size() >= kScanMinToken) {
        if (!out.empty()) out.push_back('\n');
        out += run;
    }
    return out;
}

void add_tokens(ServerScan& out, std::string_view tokens,
               std::string_view source, std::string_view note) {
    std::size_t at = 0;
    while (at <= tokens.size()) {
        const std::size_t nl = tokens.find('\n', at);
        const std::size_t end =
            nl == std::string_view::npos ? tokens.size() : nl;
        std::string token = strip_value_punctuation(
            trim_copy(tokens.substr(at, end - at)));
        if (nl == std::string_view::npos) at = tokens.size() + 1;
        else at = nl + 1;
        if (token.size() < 4 || token.size() > 255) continue;
        while (!token.empty() &&
               (token.back() == '.' || token.back() == ':' ||
                token.back() == ',' || token.back() == ';'))
            token.pop_back();
        if (token.empty() || secret_token(token) || hex_looking(token))
            continue;
        if (token.find('=') != std::string::npos) continue;

        // The shape test runs on the host part; the optional :port suffix is
        // accepted here and parsed again by add_value().
        std::string shape = token;
        std::string_view port_text;
        const std::size_t colon = token.find(':');
        if (colon != std::string::npos) {
            port_text = std::string_view(token).substr(colon + 1);
            shape.resize(colon);
        }
        if (!port_text.empty()) {
            if (port_text.size() > 5) continue;
                             bool digits = true;
            for (const char c : port_text)
                if (c < '0' || c > '9') digits = false;
            if (!digits) continue;
        }
        if (!host_shaped(shape) && !label_shaped(shape)) continue;
        add_value(out, token, "", 0, false, source, note);
    }
}

bool scan_text_impl(std::string_view text, std::string_view source,
                    ServerScan& out) {
    out.servers.clear();
    out.binary = false;
    out.truncated = false;

    std::string plain;
    plain.reserve(text.size());
    std::size_t zeros = 0;
    for (const char c : text) {
        if (c == '\0') {
            ++zeros;
            continue;
        }
        plain.push_back(c);
    }
    if (zeros != 0) out.binary = true;
    if (parse_ini_text(plain, source, out)) return true;

    if (zeros == 0) {
        add_tokens(out, extract_ascii(plain), source, "ascii");
        return !out.servers.empty();
    }

    std::size_t printable = 0;
    const std::string decoded = decode_utf16le(text, printable);
    (void)printable;
    add_tokens(out, extract_ascii(decoded), source, "binary; utf16le");
    if (out.servers.empty())
        add_tokens(out, extract_ascii(plain), source, "binary; ascii");
    return !out.servers.empty();
}

} // namespace

const char* connection_kind_name(ConnectionKind kind) noexcept {
    switch (kind) {
        case ConnectionKind::Mt5: return "mt5";
        case ConnectionKind::CTrade: return "ctrade";
        case ConnectionKind::Fix44: return "fix44";
        case ConnectionKind::Mt4: return "mt4";
        case ConnectionKind::CTrader: return "ctrader-venue";
        case ConnectionKind::Feed: return "feed";
    }
    return "mt5";
}

bool parse_connection_kind(std::string_view text, ConnectionKind& out) noexcept {
    const std::string key = lower_copy(trim_copy(text));
    if (key == "mt5" || key == "mt-5" || key == "metatrader5") {
        out = ConnectionKind::Mt5;
        return true;
    }
    if (key == "ctrade" || key == "c-trader" || key == "cfix" ||
        key == "ctrader") {
        out = ConnectionKind::CTrade;
        return true;
    }
    if (key == "fix44" || key == "fix-4.4" || key == "fix4.4" ||
        key == "fix") {
        out = ConnectionKind::Fix44;
        return true;
    }
    if (key == "mt4" || key == "mt-4" || key == "metatrader4") {
        out = ConnectionKind::Mt4;
        return true;
    }
    // Newer kinds use distinct tokens. Plain "ctrader" stays mapped to CTrade
    // above so legacy catalogue files keep their meaning.
    if (key == "ctrader-venue" || key == "ctrader_venue") {
        out = ConnectionKind::CTrader;
        return true;
    }
    if (key == "feed" || key == "udp" || key == "dpdk" ||
        key == "replay") {
        out = ConnectionKind::Feed;
        return true;
    }
    return false;
}

std::string catalogue_key(std::string_view server, std::string_view host,
                          std::uint16_t port) {
    if (!host.empty()) {
        std::string key = lower_copy(host);
        key.push_back(':');
        key += std::to_string(port);
        return key;
    }
    return lower_copy(server);
}

bool valid_network_host(std::string_view host) noexcept {
    if (host.empty() || host.size() > 255) return false;
    if (host.front() == '.' || host.back() == '.') return false;
    std::size_t label_start = 0;
    for (std::size_t i = 0; i <= host.size(); ++i) {
        const bool at_end = i == host.size();
        const char c = at_end ? '.' : host[i];
        if (c == '.') {
            const std::size_t length = i - label_start;
            if (length == 0 || length > 63) return false;
            if (!std::isalnum(
                    static_cast<unsigned char>(host[label_start])))
                return false;
            if (!std::isalnum(
                    static_cast<unsigned char>(host[i - 1])))
                return false;
            label_start = i + 1;
            continue;
        }
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-')
            return false;
    }
    return true;
}

bool catalogue_upsert(std::vector<DiscoveredServer>& entries,
                      DiscoveredServer server, bool* added,
                      std::string* error) {
    if (added != nullptr) *added = false;
    if (server.server.empty() && server.host.empty()) {
        set_error(error, "entry has neither server nor host");
        return false;
    }
    if (!server.host.empty() && !valid_network_host(server.host)) {
        set_error(error, "entry host is not a bare network name");
        return false;
    }
    if (secret_token(server.note)) {
        set_error(error, "entry note looks like credential data");
        return false;
    }
    switch (server.kind) {
        case ConnectionKind::Mt5:
        case ConnectionKind::CTrade:
        case ConnectionKind::Fix44:
        case ConnectionKind::Mt4:
        case ConnectionKind::CTrader:
        case ConnectionKind::Feed:
            break;
        default:
            set_error(error, "entry kind is unknown");
            return false;
    }
    server.server = sanitize_field(server.server, kServerMax);
    server.host = sanitize_field(server.host, kHostMax);
    server.source = sanitize_field(server.source, kSourceMax);
    server.note = sanitize_field(server.note, kNoteMax);
    if (server.server.empty()) server.server = server.host;

    const std::string key =
        catalogue_key(server.server, server.host, server.port);
    for (auto& existing : entries) {
        if (catalogue_key(existing.server, existing.host, existing.port) !=
            key) {
            continue;
        }
        const double latency = existing.latency_ms;
        const std::string source = existing.source;
        const std::string note = existing.note;
        const bool trade =
            existing.trade_discovery || server.trade_discovery;
        existing = std::move(server);
        existing.trade_discovery = trade;
        if (existing.source.empty()) existing.source = source;
        if (existing.note.empty()) existing.note = note;
        if (existing.latency_ms < 0.0) existing.latency_ms = latency;
        return true;
    }
    if (entries.size() >= kCatalogueMaxEntries) {
        set_error(error, "catalogue is at its 512 entry cap");
        return false;
    }
    entries.push_back(std::move(server));
    if (added != nullptr) *added = true;
    return true;
}

bool catalogue_remove(std::vector<DiscoveredServer>& entries,
                      std::string_view key) noexcept {
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (catalogue_key(it->server, it->host, it->port) != key) continue;
        entries.erase(it);
        return true;
    }
    return false;
}

const DiscoveredServer* catalogue_find(
    const std::vector<DiscoveredServer>& entries, std::string_view key) noexcept {
    for (const auto& entry : entries) {
        if (catalogue_key(entry.server, entry.host, entry.port) == key)
            return &entry;
    }
    return nullptr;
}

std::vector<const DiscoveredServer*> catalogue_view(
    const std::vector<DiscoveredServer>& entries,
    const CatalogueFilter& filter, CatalogueSort sort) {
    std::vector<const DiscoveredServer*> out;
    out.reserve(entries.size());
    for (const auto& entry : entries) {
        switch (entry.kind) {
            case ConnectionKind::Mt5:
                if (!filter.mt5) continue;
                break;
            case ConnectionKind::CTrade:
                if (!filter.ctrade) continue;
                break;
            case ConnectionKind::Fix44:
                if (!filter.fix44) continue;
                break;
            case ConnectionKind::Mt4:
                if (!filter.mt4) continue;
                break;
            case ConnectionKind::CTrader:
                if (!filter.ctrader) continue;
                break;
            case ConnectionKind::Feed:
                if (!filter.feed) continue;
                break;
            default:
                continue;
        }
        if (filter.trade_only && !entry.trade_discovery) continue;
        if (filter.reachable_only && entry.latency_ms < 0.0) continue;
        if (!filter.text.empty()) {
            if (!contains_ci(entry.server, filter.text) &&
                !contains_ci(entry.host, filter.text) &&
                !contains_ci(entry.source, filter.text) &&
                !contains_ci(entry.note, filter.text)) {
                continue;
            }
        }
        out.push_back(&entry);
    }
    if (sort == CatalogueSort::Latency) {
        std::stable_sort(
            out.begin(), out.end(),
            [](const DiscoveredServer* a, const DiscoveredServer* b) {
                const bool a_ok = a->latency_ms >= 0.0;
                const bool b_ok = b->latency_ms >= 0.0;
                if (a_ok != b_ok) return a_ok;
                if (a_ok && a->latency_ms != b->latency_ms)
                    return a->latency_ms < b->latency_ms;
                if (a->server != b->server)
                    return iless(a->server, b->server);
                if (a->host != b->host)
                    return iless(a->host, b->host);
                return a->port < b->port;
            });
    } else {
        std::stable_sort(
            out.begin(), out.end(),
            [](const DiscoveredServer* a, const DiscoveredServer* b) {
                if (a->server != b->server)
                    return iless(a->server, b->server);
                if (a->host != b->host)
                    return iless(a->host, b->host);
                return a->port < b->port;
            });
    }
    return out;
}

// MT4 writes servers.ini as an encoded blob (first bytes are not '[' or a
// comment), so ASCII/UTF-16 token scraping produces random short strings that
// look like labels. For MT4 accept a file only when it actually parses as text
// INI with at least one section header; otherwise fail closed and say so.
bool mt4_text_looks_like_ini(std::string_view text) {
    std::size_t at = 0;
    bool saw_section = false;
    while (at < text.size()) {
        const std::size_t nl = text.find('\n', at);
        const std::size_t end = nl == std::string_view::npos ? text.size() : nl;
        std::string line = trim_copy(text.substr(at, end - at));
        at = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        if (line.empty()) continue;
        const unsigned char first = static_cast<unsigned char>(line.front());
        if (first < 0x20 || first > 0x7e) return false;  // control/high byte
        if (line.front() == '#' || line.front() == ';') continue;
        if (line.front() == '[') {
            if (line.find(']') == std::string::npos) return false;
            saw_section = true;
            continue;
        }
        if (line.find('=') == std::string::npos) return false;
    }
    return saw_section;
}

bool scan_server_text(std::string_view text,
                      std::string_view source_leaf, ConnectionKind kind,
                      ServerScan& out, std::string* error) {
    out = ServerScan{};
    out.kind = kind;
    if (error != nullptr) error->clear();
    if (kind == ConnectionKind::Mt4) {
        std::string stripped(text);
        stripped.erase(std::remove(stripped.begin(), stripped.end(), '\0'),
                       stripped.end());
        if (!mt4_text_looks_like_ini(stripped)) {
            set_error(error,
                      "MT4 server file is not readable INI text (the terminal "
                      "stores it encoded); export the server list instead");
            return false;
        }
    }
    if (text.empty()) {
        set_error(error, "server list is empty");
        return false;
    }
    if (text.size() > kServerScanMaxBytes) {
        set_error(error, "server list is larger than 8 MiB");
        return false;
    }
    const std::string leaf =
        sanitize_field(leaf_name(std::string(source_leaf)), kSourceMax);
    if (leaf.empty()) {
        set_error(error, "server list source name is empty");
        return false;
    }
    if (secret_looking_leaf(leaf)) {
        set_error(error,
                  "refusing a credential-like source name: " + leaf);
        return false;
    }
    scan_text_impl(text, leaf, out);
    for (auto& entry : out.servers) entry.source = leaf;
    out.bytes_read = text.size();
    return true;
}

bool scan_server_file(const std::string& path, ConnectionKind kind,
                      ServerScan& out, std::string* error) {
    out = ServerScan{};
    out.kind = kind;
    if (error != nullptr) error->clear();
    if (path.empty()) {
        set_error(error, "server file path is empty");
        return false;
    }
    const std::string leaf = leaf_name(path);
    if (leaf.empty()) {
        set_error(error, "server file name is empty");
        return false;
    }
    if (secret_looking_leaf(leaf)) {
        set_error(error, "refusing a credential-like file name: " + leaf);
        return false;
    }
    if (!known_extension(leaf)) {
        set_error(error,
                  "unsupported server file extension (use .dat/.ini)");
        return false;
    }

    std::error_code ec;
    const Path target(path);
    const std::uintmax_t size = std::filesystem::file_size(target, ec);
    if (ec || !std::filesystem::is_regular_file(target, ec)) {
        set_error(error, "cannot read server file: " + leaf);
        return false;
    }
    if (size == 0) {
        set_error(error, "server file is empty: " + leaf);
        return false;
    }
    if (size > kServerScanMaxBytes) {
        set_error(error, "server file is larger than 8 MiB: " + leaf);
        return false;
    }
    std::ifstream in(target, std::ios::binary);
    if (!in) {
        set_error(error, "cannot open server file: " + leaf);
        return false;
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!in || in.gcount() != static_cast<std::streamsize>(bytes.size())) {
        set_error(error, "cannot read server file: " + leaf);
        return false;
    }
    if (kind == ConnectionKind::Mt4) {
        // A real MT4 servers.ini is an encoded blob; token scraping would turn
        // it into junk labels. Fail closed unless the bytes are real INI text.
        std::string probe(bytes);
        probe.erase(std::remove(probe.begin(), probe.end(), '\0'),
                    probe.end());
        if (!mt4_text_looks_like_ini(probe)) {
            set_error(error,
                      "MT4 server file is not readable INI text (the terminal "
                      "stores it encoded); export the server list instead");
            return false;
        }
    }
    scan_text_impl(bytes, leaf, out);
    for (auto& entry : out.servers) entry.source = leaf;
    out.bytes_read = static_cast<std::size_t>(size);
    return true;
}

bool scan_mt5_server_file(const std::string& path, ServerScan& out,
                          std::string* error) {
    return scan_server_file(path, ConnectionKind::Mt5, out, error);
}

bool scan_mt5_server_text(std::string_view text,
                          std::string_view source_leaf,
                          ServerScan& out, std::string* error) {
    return scan_server_text(text, source_leaf, ConnectionKind::Mt5, out,
                            error);
}

namespace {

std::string catalogue_line(const DiscoveredServer& entry) {
    std::string line = "HFTCAT1|";
    line += connection_kind_name(entry.kind);
    line += '|';
    line += entry.trade_discovery ? '1' : '0';
    line += '|';
    line += sanitize_field(entry.server, kServerMax);
    line += '|';
    line += sanitize_field(entry.host, kHostMax);
    line += '|';
    line += std::to_string(static_cast<unsigned>(entry.port));
    line += '|';
    line += sanitize_field(entry.source, kSourceMax);
    line += '|';
    line += sanitize_field(entry.note, kNoteMax);
    return line;
}

std::string serialize_catalogue(
    const std::vector<DiscoveredServer>& entries) {
    std::string body = "HFTCAT1\n";
    for (const auto& entry : entries) {
        body += catalogue_line(entry);
        body.push_back('\n');
    }
    return body;
}

bool ascii_only(std::string_view text) {
    for (const unsigned char c : text) {
        if (!is_ascii_printable(c)) return false;
    }
    return true;
}

bool split_catalogue_line(std::string_view line,
                          std::vector<std::string>& fields) {
    fields.clear();
    std::size_t at = 0;
    while (at <= line.size()) {
        const std::size_t bar = line.find('|', at);
        const std::size_t end =
            bar == std::string_view::npos ? line.size() : bar;
        fields.emplace_back(line.substr(at, end - at));
        if (bar == std::string_view::npos) break;
        at = bar + 1;
    }
    return fields.size() == 8;
}

} // namespace

namespace {

bool parse_catalogue_record(std::string_view line, std::size_t line_no,
                            DiscoveredServer& out,
                            std::string* error) {
    std::vector<std::string> fields;
    const std::string where = "line " + std::to_string(line_no) + ": ";
    if (!split_catalogue_line(line, fields)) {
        set_error(error, where + "field count is not 8");
        return false;
    }
    if (fields[0] != "HFTCAT1") {
        set_error(error, where + "unknown record magic");
        return false;
    }
    if (!parse_connection_kind(fields[1], out.kind)) {
        set_error(error, where + "unknown kind");
        return false;
    }
    if (fields[2] == "1") {
        out.trade_discovery = true;
    } else if (fields[2] == "0") {
        out.trade_discovery = false;
    } else {
        set_error(error, where + "trade flag is not 0 or 1");
        return false;
    }
    out.server = fields[3];
    out.host = fields[4];
    if (out.server.size() > kServerMax || out.host.size() > kHostMax) {
        set_error(error, where + "server or host is too long");
        return false;
    }
    unsigned long port_val = 0;
    if (!parse_uint(fields[5], port_val) || port_val > 65535UL) {
        set_error(error, where + "port is not 0..65535");
        return false;
    }
    out.port = static_cast<std::uint16_t>(port_val);
    out.source = fields[6];
    out.note = fields[7];
    out.latency_ms = -1.0;
    if (out.source.size() > kSourceMax || out.note.size() > kNoteMax) {
        set_error(error, where + "source or note is too long");
        return false;
    }
    if (!ascii_only(out.server) || !ascii_only(out.host) ||
        !ascii_only(out.source) || !ascii_only(out.note)) {
        set_error(error, where + "value is not printable ASCII");
        return false;
    }
    if (out.server.empty() && out.host.empty()) {
        set_error(error, where + "server and host are both empty");
        return false;
    }
    if (!out.host.empty() && !valid_network_host(out.host)) {
        set_error(error, where + "host is not a bare network name");
        return false;
    }
    if (out.server.empty()) out.server = out.host;
    return true;
}

} // namespace

bool catalogue_load(const std::string& path,
                    std::vector<DiscoveredServer>& entries,
                    std::string* error) {
    std::vector<DiscoveredServer> loaded;
    if (error != nullptr) error->clear();
    if (path.empty()) {
        set_error(error, "catalogue path is empty");
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        entries.clear();
        return true;
    }
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
        set_error(error, "cannot read catalogue file");
        return false;
    }
    if (size > kCatalogueMaxFileBytes) {
        set_error(error, "catalogue is larger than 256 KiB");
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        set_error(error, "cannot open catalogue file");
        return false;
    }
    std::string line;
    std::size_t line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        line = trim_copy(line);
        if (line.empty() || line == "HFTCAT1") continue;
        if (line.size() > kLineMax) {
            set_error(error, "line " + std::to_string(line_no) +
                                    ": record is too long");
            return false;
        }
        if (loaded.size() >= kCatalogueMaxEntries) continue;
        DiscoveredServer entry;
        if (!parse_catalogue_record(line, line_no, entry, error))
            return false;
        const std::string key =
            catalogue_key(entry.server, entry.host, entry.port);
        bool duplicate = false;
        for (const auto& existing : loaded) {
            if (catalogue_key(existing.server, existing.host,
                              existing.port) == key) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            set_error(error,
                      "line " + std::to_string(line_no) +
                          ": duplicate catalogue key");
            return false;
        }
        loaded.push_back(std::move(entry));
    }
    if (in.bad()) {
        set_error(error, "cannot read catalogue file");
        return false;
    }
    entries = std::move(loaded);
    return true;
}

bool catalogue_save(const std::string& path,
                    const std::vector<DiscoveredServer>& entries,
                    std::string* error) {
    if (error != nullptr) error->clear();
    if (path.empty()) {
        set_error(error, "catalogue path is empty");
        return false;
    }
    if (entries.size() > kCatalogueMaxEntries) {
        set_error(error, "catalogue has more than 512 entries");
        return false;
    }
    for (const auto& entry : entries) {
        if (!entry.host.empty() && !valid_network_host(entry.host)) {
            set_error(error, "catalogue entry host is invalid");
            return false;
        }
        if (secret_token(entry.note)) {
            set_error(error, "catalogue entry note looks like credential data");
            return false;
        }
    }
    const std::string body = serialize_catalogue(entries);
    if (body.size() > kCatalogueMaxFileBytes) {
        set_error(error, "catalogue is larger than 256 KiB");
        return false;
    }
    const Path target(path);
    const Path parent = target.parent_path();
    std::error_code ec;
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec && !std::filesystem::exists(parent)) {
            set_error(error, "cannot create catalogue directory");
            return false;
        }
    }
    const std::string temp_path = path + ".tmp";
    {
        std::ofstream out(temp_path,
                          std::ios::binary | std::ios::trunc);
        if (!out) {
            set_error(error, "cannot open catalogue temp file");
            return false;
        }
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        out.flush();
        if (!out) {
            set_error(error, "cannot write catalogue temp file");
            return false;
        }
    }
    std::vector<DiscoveredServer> readback;
    std::string read_error;
    if (!catalogue_load(temp_path, readback, &read_error)) {
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        set_error(error, "catalogue readback failed: " + read_error);
        return false;
    }
    if (serialize_catalogue(readback) != body) {
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        set_error(error, "catalogue readback mismatch");
        return false;
    }
    std::filesystem::rename(temp_path, target, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(target, ignored);
        ec.clear();
        std::filesystem::rename(temp_path, target, ec);
    }
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        set_error(error, "cannot commit catalogue file");
        return false;
    }
    return true;
}

PingResult tcp_ping(std::string_view host, std::uint16_t port,
                    int timeout_ms) {
    PingResult result;
    if (!valid_network_host(host) || port == 0) {
        result.error_code = EINVAL;
        result.text = "invalid endpoint";
        return result;
    }
    if (timeout_ms < 50) timeout_ms = 50;
    if (timeout_ms > 10000) timeout_ms = 10000;
#ifdef _WIN32
    struct WsaInit {
        WSADATA data{};
        bool ok = false;
        WsaInit() { ok = WSAStartup(MAKEWORD(2, 2), &data) == 0; }
        ~WsaInit() {
            if (ok) WSACleanup();
        }
    };
    static WsaInit wsa;
    if (!wsa.ok) {
        result.error_code = WSAGetLastError();
        result.text = "winsock init failed";
        return result;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* list = nullptr;
    const std::string host_copy(host);
    const std::string port_text = std::to_string(port);
    const int resolved =
        getaddrinfo(host_copy.c_str(), port_text.c_str(), &hints, &list);
    if (resolved != 0 || list == nullptr) {
        result.error_code = resolved;
        result.text = "resolve failed (" + std::to_string(resolved) + ")";
        return result;
    }
    int last_error = 0;
    bool connected = false;
    double latency = -1.0;
    for (addrinfo* ai = list; ai != nullptr; ai = ai->ai_next) {
        SOCKET sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET) {
            last_error = WSAGetLastError();
            continue;
        }
        const auto attempt = std::chrono::steady_clock::now();
        const auto deadline =
            attempt + std::chrono::milliseconds(timeout_ms);
        u_long nonblock = 1;
        if (ioctlsocket(sock, FIONBIO, &nonblock) == SOCKET_ERROR) {
            last_error = WSAGetLastError();
            closesocket(sock);
            continue;
        }
        const int rc = connect(
            sock, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        bool ready = rc == 0;
        if (!ready) {
            last_error = WSAGetLastError();
            if (last_error == WSAEWOULDBLOCK ||
                last_error == WSAEINPROGRESS ||
                last_error == WSAEALREADY) {
                const auto left =
                    deadline - std::chrono::steady_clock::now();
                if (left <= std::chrono::steady_clock::duration::zero()) {
                    last_error = WSAETIMEDOUT;
                    closesocket(sock);
                    continue;
                }
                const auto ms = std::chrono::duration_cast<
                    std::chrono::milliseconds>(left).count();
                timeval tv{};
                tv.tv_sec = static_cast<long>(ms / 1000);
                tv.tv_usec = static_cast<long>((ms % 1000) * 1000);
                fd_set write_set;
                fd_set error_set;
                FD_ZERO(&write_set);
                FD_ZERO(&error_set);
                FD_SET(sock, &write_set);
                FD_SET(sock, &error_set);
                const int selected = select(
                    0, nullptr, &write_set, &error_set, &tv);
                if (selected > 0) {
                    int socket_error = 0;
                    int length = static_cast<int>(sizeof(socket_error));
                    if (getsockopt(sock, SOL_SOCKET, SO_ERROR,
                                   reinterpret_cast<char*>(&socket_error),
                                   &length) == 0) {
                        last_error = socket_error;
                        ready = socket_error == 0;
                    } else {
                        last_error = WSAGetLastError();
                    }
                } else if (selected == 0) {
                    last_error = WSAETIMEDOUT;
                } else {
                    last_error = WSAGetLastError();
                }
            }
        }
        if (ready) {
            const auto done = std::chrono::steady_clock::now();
            latency = std::chrono::duration<double, std::milli>(
                          done - attempt)
                          .count();
            connected = true;
            closesocket(sock);
            break;
        }
        closesocket(sock);
    }
    freeaddrinfo(list);
    if (connected) {
        result.ok = true;
        result.latency_ms = latency;
        char number[64] = {};
        std::snprintf(number, sizeof(number), "connected %.3f ms", latency);
        result.text = number;
    } else {
        result.error_code = last_error == 0 ? WSAECONNREFUSED : last_error;
        result.text = "connect failed (error " +
                      std::to_string(result.error_code) + ")";
    }
#else
    (void)timeout_ms;
    result.error_code = ENOSYS;
    result.text = "tcp ping unsupported on this platform";
#endif
    return result;
}

namespace {

bool comp_id_valid(std::string_view text) {
    if (text.empty() || text.size() > 20) return false;
    for (const unsigned char c : text) {
        if (!is_ascii_printable(c) || c == ' ') return false;
    }
    return true;
}

} // namespace

TradeReadiness check_mt5_trade_readiness(const Mt5Profile& profile) {
    TradeReadiness out;
    std::string name_error;
    if (!profile_name_valid(profile.name, &name_error))
        out.blockers.push_back("profile name: " + name_error);
    if (trim_copy(profile.login).empty())
        out.blockers.push_back("login reference is not set");
    if (trim_copy(profile.server).empty())
        out.blockers.push_back("server reference is not set");
    if (profile.feeder_port == 0)
        out.blockers.push_back("feeder port is not set");
    if (profile.executor_port == 0)
        out.blockers.push_back("executor port is not set");
    if (profile.feeder_port != 0 &&
        profile.feeder_port == profile.executor_port) {
        out.blockers.push_back("feeder and executor ports are the same");
    }
    out.deferred.push_back(
        "live MT5 terminal attach and EA CONNECTED");
    out.deferred.push_back(
        "Trades Discovery toggle confirmed once in the terminal");
    if (profile.password.empty()) {
        out.deferred.push_back(
            "terminal login password is entered in MT5, not here");
    }
    out.ready = out.blockers.empty();
    return out;
}

TradeReadiness check_mt4_trade_readiness(const Mt4Profile& profile) {
    TradeReadiness out;
    std::string name_error;
    if (!profile_name_valid(profile.name, &name_error))
        out.blockers.push_back("profile name: " + name_error);
    if (trim_copy(profile.login).empty())
        out.blockers.push_back("login reference is not set");
    if (trim_copy(profile.server).empty())
        out.blockers.push_back("server reference is not set");
    if (profile.feeder_port == 0)
        out.blockers.push_back("feeder port is not set");
    if (profile.executor_port == 0)
        out.blockers.push_back("executor port is not set");
    if (profile.feeder_port != 0 &&
        profile.feeder_port == profile.executor_port) {
        out.blockers.push_back("feeder and executor ports are the same");
    }
    out.deferred.push_back("live MT4 terminal attach and EA CONNECTED");
    out.deferred.push_back("Allow DLL imports enabled in the terminal");
    if (profile.password.empty()) {
        out.deferred.push_back(
            "terminal login password is entered in MT4, not here");
    }
    out.ready = out.blockers.empty();
    return out;
}

TradeReadiness check_ctrade_trade_readiness(const CTradeProfile& profile) {
    TradeReadiness out;
    std::string name_error;
    if (!profile_name_valid(profile.name, &name_error))
        out.blockers.push_back("profile name: " + name_error);
    if (!valid_network_host(profile.host))
        out.blockers.push_back("host is not a bare network name");
    if (profile.port == 0)
        out.blockers.push_back("port is not set");
    if (profile.port == 5201 && profile.use_ssl)
        out.blockers.push_back(
            "TLS is selected on the plain cFIX port 5201");
    if (profile.port == 5211 && !profile.use_ssl)
        out.blockers.push_back(
            "plain transport is selected on the TLS cFIX port 5211");
    if (!comp_id_valid(profile.sender_comp_id))
        out.blockers.push_back(
            "sender comp id must be 1..20 printable ASCII");
    if (!comp_id_valid(profile.target_comp_id))
        out.blockers.push_back(
            "target comp id must be 1..20 printable ASCII");
    if (!comp_id_valid(profile.sender_sub_id))
        out.blockers.push_back(
            "sender sub id must be 1..20 printable ASCII");
    if (profile.password.empty())
        out.blockers.push_back("password is not present on this PC");
    out.deferred.push_back("live FIX logon with the broker");
    out.deferred.push_back(
        "Trades Discovery checked on the broker session");
    out.ready = out.blockers.empty();
    return out;
}

std::string trade_readiness_text(const TradeReadiness& readiness) {
    std::string text = readiness.ready ? "READY" : "BLOCKED";
    if (!readiness.blockers.empty()) {
        text += " | missing: ";
        for (std::size_t i = 0; i < readiness.blockers.size(); ++i) {
            if (i != 0) text += "; ";
            text += readiness.blockers[i];
            if (text.size() >= 300) break;
        }
    }
    if (!readiness.deferred.empty()) {
        text += " | deferred: ";
        for (std::size_t i = 0; i < readiness.deferred.size(); ++i) {
            if (i != 0) text += "; ";
            text += readiness.deferred[i];
            if (text.size() >= 480) break;
        }
    }
    return sanitize_field(text, 480);
}

bool prefill_mt5_from_server(Mt5Profile& out, const DiscoveredServer& server,
                             std::string* error) {
    if (error != nullptr) error->clear();
    if (server.kind != ConnectionKind::Mt5) {
        set_error(error, "selected entry is not an MT5 server");
        return false;
    }
    std::string target = trim_copy(server.server);
    if (target.empty()) target = trim_copy(server.host);
    if (target.empty()) {
        set_error(error, "MT5 entry has no server reference");
        return false;
    }
    if (!ascii_only(target) || target.size() > 128) {
        set_error(error, "MT5 server reference is not printable ASCII");
        return false;
    }
    if (!server.host.empty() && !valid_network_host(server.host)) {
        set_error(error, "MT5 entry host is invalid");
        return false;
    }
    if (out.name.empty()) {
        std::string name_error;
        if (!profile_name_valid(target, &name_error)) {
            set_error(error, "MT5 server cannot be a profile name: " +
                                name_error);
            return false;
        }
        out.name = target;
    }
    out.server = target;
    return true;
}

bool prefill_mt4_from_server(Mt4Profile& out, const DiscoveredServer& server,
                             std::string* error) {
    if (error != nullptr) error->clear();
    if (server.kind != ConnectionKind::Mt4) {
        set_error(error, "selected entry is not an MT4 server");
        return false;
    }
    std::string target = trim_copy(server.server);
    if (target.empty()) target = trim_copy(server.host);
    if (target.empty()) {
        set_error(error, "MT4 entry has no server reference");
        return false;
    }
    if (!ascii_only(target) || target.size() > 128) {
        set_error(error, "MT4 server reference is not printable ASCII");
        return false;
    }
    if (!server.host.empty() && !valid_network_host(server.host)) {
        set_error(error, "MT4 entry host is invalid");
        return false;
    }
    if (out.name.empty()) {
        std::string name_error;
        if (!profile_name_valid(target, &name_error)) {
            set_error(error, "MT4 server cannot be a profile name: " +
                                name_error);
            return false;
        }
        out.name = target;
    }
    out.server = target;
    return true;
}

bool prefill_ctrade_from_server(CTradeProfile& out,
                                const DiscoveredServer& server,
                                std::string* error) {
    if (error != nullptr) error->clear();
    if (server.kind != ConnectionKind::CTrade &&
        server.kind != ConnectionKind::Fix44) {
        set_error(error, "selected entry is not a cTrade/FIX endpoint");
        return false;
    }
    std::string host = trim_copy(server.host);
    if (host.empty() && host_shaped(trim_copy(server.server)))
        host = trim_copy(server.server);
    if (host.empty() || !valid_network_host(host)) {
        set_error(error, "cTrade entry has no valid host");
        return false;
    }
    if (server.port == 5201) out.use_ssl = false;
    else if (server.port == 5211) out.use_ssl = true;
    if (server.port != 0) out.port = server.port;
    if (out.name.empty()) {
        std::string base = trim_copy(server.server);
        std::string name_error;
        if (base.empty() || !profile_name_valid(base, &name_error))
            base = host;
        if (!profile_name_valid(base, &name_error)) {
            set_error(error, "cTrade endpoint cannot be a profile name: " +
                                 name_error);
            return false;
        }
        out.name = base;
    }
    out.host = host;
    return true;
}

// --- Discovery (Batch A1) ---------------------------------------------------

bool discover_from_registry(ConnectorFamily family, ConnectionKind kind,
                            RegistryDiscovery& out, std::string* error) {
    out = RegistryDiscovery{};
    if (error != nullptr) error->clear();
    if (kind != ConnectionKind::CTrader && kind != ConnectionKind::Feed &&
        kind != ConnectionKind::Fix44) {
        set_error(error, "registry discovery produces ctrader/fix44/feed rows");
        return false;
    }
    const auto& catalogue = connector_catalogue();
    for (const auto& desc : catalogue) {
        const bool family_match = desc.family == family;
        const bool protocol_match =
            (family == ConnectorFamily::Fix &&
             (desc.protocol == ConnectorProtocol::CFix ||
              desc.protocol == ConnectorProtocol::CTraderFix));
        if (!family_match && !protocol_match) {
            ++out.skipped;
            continue;
        }
        // Deferred connectors are intentionally out of scope; never list them.
        if (desc.maturity == ConnectorMaturity::Deferred) {
            ++out.skipped;
            continue;
        }
        DiscoveredServer row;
        row.server = sanitize_field(desc.display, kServerMax);
        if (row.server.empty()) row.server = desc.id;
        row.host.clear(); // registry carries no host; source-only row
        row.port = desc.default_port;
        row.kind = kind;
        row.trade_discovery = desc.direction == ConnectorDirection::Orders ||
                              desc.direction == ConnectorDirection::Both;
        row.source = "registry";
        row.note = (desc.maturity == ConnectorMaturity::Catalogued)
                       ? ("catalogued: " + desc.id)
                       : desc.id;
        if (row.note.size() > kNoteMax) row.note.resize(kNoteMax);
        out.servers.push_back(std::move(row));
        if (out.servers.size() >= kCatalogueMaxEntries) break;
    }
    out.note = "registry family=" + std::string(connector_family_name(family)) +
               " rows=" + std::to_string(out.servers.size()) +
               " skipped=" + std::to_string(out.skipped);
    return true;
}

bool scan_replay_dir(const std::string& dir,
                     std::vector<ReplayFileInfo>& out, std::string* error) {
    out.clear();
    if (error != nullptr) error->clear();
    std::error_code ec;
    const std::filesystem::path p(dir);
    if (!std::filesystem::is_directory(p, ec)) {
        // "does not exist" and "not a directory" both mean we cannot scan it;
        // report the directory-missing case uniformly.
        if (ec || !std::filesystem::exists(p))
            set_error(error, "no such directory: " + dir);
        else
            set_error(error, "not a directory: " + dir);
        return false;
    }
    std::error_code scan_ec;
    std::filesystem::directory_iterator it(
        p, std::filesystem::directory_options::skip_permission_denied,
        scan_ec);
    if (scan_ec) {
        set_error(error, "cannot scan " + dir + ": " + scan_ec.message());
        return false;
    }
    std::size_t count = 0;
    for (; it != std::filesystem::directory_iterator(); it.increment(scan_ec)) {
        if (scan_ec) break;
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) continue;
        std::string ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        ReplayFileInfo info;
        info.leaf = it->path().filename().string();
        std::error_code sec;
        info.bytes = static_cast<std::uint64_t>(
            std::filesystem::file_size(it->path(), sec));
        if (sec) info.bytes = 0;
        if (ext == ".tfx")
            info.kind = "tfx";
        else if (ext == ".ticks")
            info.kind = "ticks";
        else
            info.kind = "other";
        out.push_back(std::move(info));
        if (++count >= 4096) break; // bounded; never unbounded enumeration
    }
    std::sort(out.begin(), out.end(),
              [](const ReplayFileInfo& a, const ReplayFileInfo& b) {
                  return a.leaf < b.leaf;
              });
    return true;
}

} // namespace hft
