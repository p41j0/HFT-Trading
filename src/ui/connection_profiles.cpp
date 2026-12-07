#include "hft/connection_profiles.hpp"

#include "hft/connections.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace hft {
namespace {

constexpr std::uint32_t kSchema = 1;
constexpr std::uintmax_t kMaxBytes = 64u * 1024u;
constexpr std::size_t kNameMax = 64;
constexpr std::string_view kDpapiPrefix = "DPAPI|";

using Path = std::filesystem::path;

void set_error(std::string* error, std::string_view text) {
    if (error != nullptr) *error = std::string(text);
}

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '\f' || c == '\v';
}

bool ieq(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return true;
}

bool iless(std::string_view a, std::string_view b) {
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < n; ++i) {
        const int la = std::tolower(static_cast<unsigned char>(a[i]));
        const int lb = std::tolower(static_cast<unsigned char>(b[i]));
        if (la != lb) return la < lb;
    }
    return a.size() < b.size();
}

std::string json_escape(std::string_view value) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(value.size() + 8);
    for (const unsigned char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out += kHex[(c >> 4) & 0x0F];
                    out += kHex[c & 0x0F];
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    return out;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool read_json_string(std::string_view body, std::size_t pos,
                       std::string& out, std::size_t& end) {
    if (pos >= body.size() || body[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < body.size()) {
        const char c = body[pos++];
        if (c == '"') {
            end = pos;
            return true;
        }
        if (c != '\\') {
            out += c;
            continue;
        }
        if (pos >= body.size()) return false;
        const char esc = body[pos++];
        switch (esc) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                if (pos + 4 > body.size()) return false;
                int v = 0;
                for (int i = 0; i < 4; ++i) {
                    const int h = hex_digit(
                        body[pos + static_cast<std::size_t>(i)]);
                    if (h < 0) return false;
                    v = v * 16 + h;
                }
                pos += 4;
                if (v < 0 || v > 0x7F) return false;
                out += static_cast<char>(v);
                break;
            }
            default: return false;
        }
    }
    return false;
}

bool find_field(std::string_view body, std::string_view key,
                std::size_t& value_pos) {
    std::string needle;
    needle.reserve(key.size() + 2);
    needle.push_back('"');
    needle.append(key);
    needle.push_back('"');
    std::size_t at = 0;
    while ((at = body.find(needle, at)) != std::string_view::npos) {
        std::size_t p = at + needle.size();
        while (p < body.size() && is_space(body[p])) ++p;
        if (p < body.size() && body[p] == ':') {
            value_pos = p + 1;
            return true;
        }
        at += needle.size();
    }
    return false;
}

bool read_bool_field(std::string_view body, std::string_view key, bool& out) {
    std::size_t p = 0;
    if (!find_field(body, key, p)) return false;
    while (p < body.size() && is_space(body[p])) ++p;
    if (p < body.size() && body[p] == '"') ++p;
    if (body.compare(p, 4, "true") == 0) {
        out = true;
        return true;
    }
    if (body.compare(p, 5, "false") == 0) {
        out = false;
        return true;
    }
    if (p < body.size() && (body[p] == '1' || body[p] == '0')) {
        out = body[p] == '1';
        return true;
    }
    return false;
}

bool read_string_field(std::string_view body, std::string_view key,
                       std::string& out) {
    std::size_t p = 0;
    if (!find_field(body, key, p)) return false;
    while (p < body.size() && is_space(body[p])) ++p;
    std::size_t end = 0;
    return read_json_string(body, p, out, end);
}

bool read_u16_field(std::string_view body, std::string_view key,
                    std::uint16_t def, std::uint16_t& out) {
    std::size_t p = 0;
    if (!find_field(body, key, p)) {
        out = def;
        return true;
    }
    while (p < body.size() && is_space(body[p])) ++p;
    bool quoted = false;
    if (p < body.size() && body[p] == '"') {
        quoted = true;
        ++p;
    }
    if (p >= body.size() ||
        !std::isdigit(static_cast<unsigned char>(body[p])))
        return false;
    long value = 0;
    while (p < body.size() &&
           std::isdigit(static_cast<unsigned char>(body[p]))) {
        value = value * 10 + (body[p] - '0');
        if (value > 65535) return false;
        ++p;
    }
    if (quoted && (p >= body.size() || body[p] != '"')) return false;
    out = static_cast<std::uint16_t>(value);
    return true;
}

Path kind_dir(const std::string& root, const char* kind) {
    return Path(root) / kind;
}

Path profile_file(const std::string& root, const char* kind,
                  std::string_view name) {
    return kind_dir(root, kind) / (std::string(name) + ".json");
}

bool read_file(const Path& path, std::string& body, std::string* error) {
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        set_error(error, "file not found");
        return false;
    }
    if (size == 0) {
        set_error(error, "file is empty");
        return false;
    }
    if (size > kMaxBytes) {
        set_error(error, "file is too large");
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        set_error(error, "cannot open file");
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    body = ss.str();
    return true;
}

bool write_profile(const std::string& root, const char* kind,
                   std::string_view name, const std::string& body,
                   std::string* error) {
    std::error_code ec;
    const Path dir = kind_dir(root, kind);
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        set_error(error, "cannot create profile directory");
        return false;
    }
    const Path path = dir / (std::string(name) + ".json");
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        set_error(error, "cannot write profile file");
        return false;
    }
    out << body;
    out.flush();
    if (!out) {
        set_error(error, "cannot write profile file");
        return false;
    }
    return true;
}

bool decode_password(const std::string& stored, std::string& plain) {
    if (stored.rfind(kDpapiPrefix, 0) == 0) {
        plain = dpapi_unprotect(stored);
        return !plain.empty();
    }
    plain = stored;
    return true;
}

std::string serialize_mt5(const Mt5Profile& p, bool& ok) {
    ok = true;
    const std::string encrypted = dpapi_protect(p.password);
    if (!p.password.empty() && encrypted.empty()) {
        ok = false;
        return {};
    }
    std::ostringstream out;
    out << "{\n"
        << "  \"schema\": " << kSchema << ",\n"
        << "  \"kind\": \"mt5\",\n"
        << "  \"name\": \"" << json_escape(p.name) << "\",\n"
        << "  \"feeder_port\": " << p.feeder_port << ",\n"
        << "  \"executor_port\": " << p.executor_port << ",\n"
        << "  \"login\": \"" << json_escape(p.login) << "\",\n"
        << "  \"password\": \"" << json_escape(encrypted) << "\",\n"
        << "  \"server\": \"" << json_escape(p.server) << "\"\n"
        << "}\n";
    return out.str();
}

std::string serialize_mt4(const Mt4Profile& p, bool& ok) {
    ok = true;
    const std::string encrypted = dpapi_protect(p.password);
    if (!p.password.empty() && encrypted.empty()) {
        ok = false;
        return {};
    }
    std::ostringstream out;
    out << "{\n"
        << "  \"schema\": " << kSchema << ",\n"
        << "  \"kind\": \"mt4\",\n"
        << "  \"name\": \"" << json_escape(p.name) << "\",\n"
        << "  \"feeder_port\": " << p.feeder_port << ",\n"
        << "  \"executor_port\": " << p.executor_port << ",\n"
        << "  \"login\": \"" << json_escape(p.login) << "\",\n"
        << "  \"password\": \"" << json_escape(encrypted) << "\",\n"
        << "  \"server\": \"" << json_escape(p.server) << "\"\n"
        << "}\n";
    return out.str();
}

std::string serialize_ctrade(const CTradeProfile& p, bool& ok) {
    ok = true;
    const std::string encrypted = dpapi_protect(p.password);
    if (!p.password.empty() && encrypted.empty()) {
        ok = false;
        return {};
    }
    std::ostringstream out;
    out << "{\n"
        << "  \"schema\": " << kSchema << ",\n"
        << "  \"kind\": \"ctrade\",\n"
        << "  \"name\": \"" << json_escape(p.name) << "\",\n"
        << "  \"host\": \"" << json_escape(p.host) << "\",\n"
        << "  \"port\": " << p.port << ",\n"
        << "  \"use_ssl\": " << (p.use_ssl ? 1 : 0) << ",\n"
        << "  \"password\": \"" << json_escape(encrypted) << "\",\n"
        << "  \"sender_comp_id\": \"" << json_escape(p.sender_comp_id)
        << "\",\n"
        << "  \"target_comp_id\": \"" << json_escape(p.target_comp_id)
        << "\",\n"
        << "  \"sender_sub_id\": \"" << json_escape(p.sender_sub_id) << "\",\n"
        << "  \"username\": \"" << json_escape(p.username) << "\"\n"
        << "}\n";
    return out.str();
}

bool parse_mt5(const std::string& body, Mt5Profile& out, std::string* error) {
    std::uint16_t schema = 0;
    if (!read_u16_field(body, "schema", 0, schema) || schema != kSchema) {
        set_error(error, "unsupported MT5 profile schema");
        return false;
    }
    std::string kind;
    if (!read_string_field(body, "kind", kind) || !ieq(kind, "mt5")) {
        set_error(error, "not an MT5 profile");
        return false;
    }
    if (!read_string_field(body, "name", out.name) ||
        !profile_name_valid(out.name, error)) {
        return false;
    }
    if (!read_u16_field(body, "feeder_port", 20003, out.feeder_port) ||
        !read_u16_field(body, "executor_port", 21003, out.executor_port) ||
        out.feeder_port == 0 || out.executor_port == 0) {
        set_error(error, "invalid MT5 ports");
        return false;
    }
    read_string_field(body, "login", out.login);
    read_string_field(body, "server", out.server);
    std::string stored;
    if (read_string_field(body, "password", stored) &&
        !decode_password(stored, out.password)) {
        set_error(error, "cannot decrypt MT5 password");
        return false;
    }
    return true;
}

bool parse_mt4(const std::string& body, Mt4Profile& out, std::string* error) {
    std::uint16_t schema = 0;
    if (!read_u16_field(body, "schema", 0, schema) || schema != kSchema) {
        set_error(error, "unsupported MT4 profile schema");
        return false;
    }
    std::string kind;
    if (!read_string_field(body, "kind", kind) || !ieq(kind, "mt4")) {
        set_error(error, "not an MT4 profile");
        return false;
    }
    if (!read_string_field(body, "name", out.name) ||
        !profile_name_valid(out.name, error)) {
        return false;
    }
    if (!read_u16_field(body, "feeder_port", 20004, out.feeder_port) ||
        !read_u16_field(body, "executor_port", 21004, out.executor_port) ||
        out.feeder_port == 0 || out.executor_port == 0) {
        set_error(error, "invalid MT4 ports");
        return false;
    }
    read_string_field(body, "login", out.login);
    read_string_field(body, "server", out.server);
    std::string stored;
    if (read_string_field(body, "password", stored) &&
        !decode_password(stored, out.password)) {
        set_error(error, "cannot decrypt MT4 password");
        return false;
    }
    return true;
}

bool parse_ctrade(const std::string& body, CTradeProfile& out,
                  std::string* error) {
    std::uint16_t schema = 0;
    if (!read_u16_field(body, "schema", 0, schema) || schema != kSchema) {
        set_error(error, "unsupported cTrade profile schema");
        return false;
    }
    std::string kind;
    if (!read_string_field(body, "kind", kind) || !ieq(kind, "ctrade")) {
        set_error(error, "not a cTrade profile");
        return false;
    }
    if (!read_string_field(body, "name", out.name) ||
        !profile_name_valid(out.name, error)) {
        return false;
    }
    if (!read_string_field(body, "host", out.host) || out.host.empty()) {
        set_error(error, "cTrade profile has no host");
        return false;
    }
    if (!read_u16_field(body, "port", 5201, out.port) || out.port == 0) {
        set_error(error, "invalid cTrade port");
        return false;
    }
    read_bool_field(body, "use_ssl", out.use_ssl);
    read_string_field(body, "sender_comp_id", out.sender_comp_id);
    read_string_field(body, "target_comp_id", out.target_comp_id);
        read_string_field(body, "sender_sub_id", out.sender_sub_id);
        read_string_field(body, "username", out.username);
        if (out.target_comp_id.empty()) out.target_comp_id = "cServer";
    if (out.sender_sub_id.empty()) out.sender_sub_id = "QUOTE";
    if (out.sender_comp_id.empty()) {
        set_error(error, "cTrade profile has no SenderCompID");
        return false;
    }
    std::string stored;
    if (read_string_field(body, "password", stored) &&
        !decode_password(stored, out.password)) {
        set_error(error, "cannot decrypt cTrade password");
        return false;
    }
    return true;
}

template <typename T>
void sort_profiles(std::vector<T>& profiles) {
    std::sort(profiles.begin(), profiles.end(), [](const T& a, const T& b) {
        return iless(a.name, b.name);
    });
}

std::string load_label(const char* kind, std::string_view name) {
    return std::string(kind) + " profile '" + std::string(name) + "'";
}

} // namespace

bool profile_name_valid(std::string_view name, std::string* error) {
    if (error != nullptr) error->clear();
    if (name.empty()) {
        set_error(error, "name is empty");
        return false;
    }
    if (name.size() > kNameMax) {
        set_error(error, "name is longer than 64 characters");
        return false;
    }
    if (is_space(name.front()) || is_space(name.back())) {
        set_error(error, "name has leading or trailing whitespace");
        return false;
    }
    if (name.back() == '.') {
        set_error(error, "name must not end with a dot");
        return false;
    }
    if (name == "." || name == "..") {
        set_error(error, "name must not be . or ..");
        return false;
    }
    for (const unsigned char c : name) {
        if (c < 0x20 || c == 0x7F) {
            set_error(error, "name contains a control character");
            return false;
        }
        if (std::strchr("<>:\"/\\|?*", static_cast<char>(c)) != nullptr) {
            set_error(error, "name contains a reserved Windows character");
            return false;
        }
    }
    std::string base(name);
    const std::size_t dot = base.find('.');
    if (dot != std::string::npos) base.resize(dot);
    for (char& c : base)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    static const char* kDevices[] = {
        "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4",
        "COM5", "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3",
        "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    for (const char* device : kDevices) {
        if (base == device) {
            set_error(error, "name is a reserved Windows device name");
            return false;
        }
    }
    return true;
}

std::string profile_default_root() {
#ifdef _WIN32
    if (const char* base = std::getenv("LOCALAPPDATA")) {
        if (base[0] != '\0')
            return std::string(base) + "\\hft-platform\\profiles";
    }
#endif
    return {};
}

ProfileStore::ProfileStore() : root_(profile_default_root()) {}

ProfileStore::ProfileStore(std::string root) : root_(std::move(root)) {}

bool ProfileStore::available() const noexcept {
#ifdef _WIN32
    return !root_.empty();
#else
    (void)root_;
    return false;
#endif
}

std::vector<Mt5Profile> ProfileStore::mt5_profiles(std::string* error) const {
    std::vector<Mt5Profile> out;
#ifdef _WIN32
    if (error != nullptr) error->clear();
    if (!available()) {
        set_error(error, "profile store unavailable");
        return out;
    }
    std::error_code ec;
    const Path dir = kind_dir(root_, "mt5");
    for (std::filesystem::directory_iterator it(dir, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file() || it->path().extension() != ".json")
            continue;
        std::string body;
        std::string parse_error;
        Mt5Profile profile;
        if (!read_file(it->path(), body, &parse_error) ||
            !parse_mt5(body, profile, &parse_error)) {
            set_error(error, parse_error + " (" +
                               it->path().filename().string() + ")");
            continue;
        }
        out.push_back(std::move(profile));
    }
    sort_profiles(out);
#else
    (void)error;
#endif
    return out;
}

std::vector<Mt4Profile> ProfileStore::mt4_profiles(std::string* error) const {
    std::vector<Mt4Profile> out;
#ifdef _WIN32
    if (error != nullptr) error->clear();
    if (!available()) {
        set_error(error, "profile store unavailable");
        return out;
    }
    std::error_code ec;
    const Path dir = kind_dir(root_, "mt4");
    for (std::filesystem::directory_iterator it(dir, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file() || it->path().extension() != ".json")
            continue;
        std::string body;
        std::string parse_error;
        Mt4Profile profile;
        if (!read_file(it->path(), body, &parse_error) ||
            !parse_mt4(body, profile, &parse_error)) {
            set_error(error, parse_error + " (" +
                               it->path().filename().string() + ")");
            continue;
        }
        out.push_back(std::move(profile));
    }
    sort_profiles(out);
#else
    (void)error;
#endif
    return out;
}

std::vector<CTradeProfile> ProfileStore::ctrade_profiles(
    std::string* error) const {
    std::vector<CTradeProfile> out;
#ifdef _WIN32
    if (error != nullptr) error->clear();
    if (!available()) {
        set_error(error, "profile store unavailable");
        return out;
    }
    std::error_code ec;
    const Path dir = kind_dir(root_, "ctrade");
    for (std::filesystem::directory_iterator it(dir, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file() || it->path().extension() != ".json")
            continue;
        std::string body;
        std::string parse_error;
        CTradeProfile profile;
        if (!read_file(it->path(), body, &parse_error) ||
            !parse_ctrade(body, profile, &parse_error)) {
            set_error(error, parse_error + " (" +
                               it->path().filename().string() + ")");
            continue;
        }
        out.push_back(std::move(profile));
    }
    sort_profiles(out);
#else
    (void)error;
#endif
    return out;
}

bool ProfileStore::load_mt5(std::string_view name, Mt5Profile& out,
                            std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(name, &name_error)) {
        set_error(error, "invalid MT5 profile name: " + name_error);
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    std::string body;
    std::string read_error;
    if (!read_file(profile_file(root_, "mt5", name), body, &read_error) ||
        !parse_mt5(body, out, &read_error)) {
        set_error(error, load_label("MT5", name) + ": " + read_error);
        return false;
    }
    if (!ieq(out.name, name)) {
        set_error(error, load_label("MT5", name) + ": name mismatch");
        return false;
    }
    return true;
}

bool ProfileStore::load_mt4(std::string_view name, Mt4Profile& out,
                            std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(name, &name_error)) {
        set_error(error, "invalid MT4 profile name: " + name_error);
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    std::string body;
    std::string read_error;
    if (!read_file(profile_file(root_, "mt4", name), body, &read_error) ||
        !parse_mt4(body, out, &read_error)) {
        set_error(error, load_label("MT4", name) + ": " + read_error);
        return false;
    }
    if (!ieq(out.name, name)) {
        set_error(error, load_label("MT4", name) + ": name mismatch");
        return false;
    }
    return true;
}

bool ProfileStore::load_ctrade(std::string_view name, CTradeProfile& out,
                               std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(name, &name_error)) {
        set_error(error, "invalid cTrade profile name: " + name_error);
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    std::string body;
    std::string read_error;
    if (!read_file(profile_file(root_, "ctrade", name), body, &read_error) ||
        !parse_ctrade(body, out, &read_error)) {
        set_error(error, load_label("cTrade", name) + ": " + read_error);
        return false;
    }
    if (!ieq(out.name, name)) {
        set_error(error, load_label("cTrade", name) + ": name mismatch");
        return false;
    }
    return true;
}

bool ProfileStore::save_mt5(const Mt5Profile& p, std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(p.name, &name_error)) {
        set_error(error, "invalid MT5 profile name: " + name_error);
        return false;
    }
    if (p.feeder_port == 0 || p.executor_port == 0) {
        set_error(error, "MT5 ports must be 1-65535");
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    bool ok = false;
    const std::string body = serialize_mt5(p, ok);
    if (!ok) {
        set_error(error, "could not DPAPI-encrypt MT5 password");
        return false;
    }
    return write_profile(root_, "mt5", p.name, body, error);
}

bool ProfileStore::save_mt4(const Mt4Profile& p, std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(p.name, &name_error)) {
        set_error(error, "invalid MT4 profile name: " + name_error);
        return false;
    }
    if (p.feeder_port == 0 || p.executor_port == 0) {
        set_error(error, "MT4 ports must be 1-65535");
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    bool ok = false;
    const std::string body = serialize_mt4(p, ok);
    if (!ok) {
        set_error(error, "could not DPAPI-encrypt MT4 password");
        return false;
    }
    return write_profile(root_, "mt4", p.name, body, error);
}

bool ProfileStore::save_ctrade(const CTradeProfile& p,
                               std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(p.name, &name_error)) {
        set_error(error, "invalid cTrade profile name: " + name_error);
        return false;
    }
    if (p.host.empty()) {
        set_error(error, "cTrade host is empty");
        return false;
    }
    if (p.port == 0) {
        set_error(error, "cTrade port must be 1-65535");
        return false;
    }
    if (p.sender_comp_id.empty() || p.target_comp_id.empty()) {
        set_error(error, "cTrade SenderCompID/TargetCompID is empty");
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    bool ok = false;
    const std::string body = serialize_ctrade(p, ok);
    if (!ok) {
        set_error(error, "could not DPAPI-encrypt cTrade password");
        return false;
    }
    return write_profile(root_, "ctrade", p.name, body, error);
}

bool ProfileStore::delete_mt5(std::string_view name,
                              std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(name, &name_error)) {
        set_error(error, "invalid MT5 profile name: " + name_error);
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    std::error_code ec;
    const bool removed = std::filesystem::remove(
        profile_file(root_, "mt5", name), ec);
    if (!removed || ec) {
        set_error(error, "MT5 profile could not be deleted");
        return false;
    }
    return true;
}

bool ProfileStore::delete_mt4(std::string_view name,
                              std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(name, &name_error)) {
        set_error(error, "invalid MT4 profile name: " + name_error);
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    std::error_code ec;
    const bool removed = std::filesystem::remove(
        profile_file(root_, "mt4", name), ec);
    if (!removed || ec) {
        set_error(error, "MT4 profile could not be deleted");
        return false;
    }
    return true;
}

bool ProfileStore::delete_ctrade(std::string_view name,
                                 std::string* error) const {
    if (error != nullptr) error->clear();
    std::string name_error;
    if (!profile_name_valid(name, &name_error)) {
        set_error(error, "invalid cTrade profile name: " + name_error);
        return false;
    }
    if (!available()) {
        set_error(error, "profile store unavailable");
        return false;
    }
    std::error_code ec;
    const bool removed = std::filesystem::remove(
        profile_file(root_, "ctrade", name), ec);
    if (!removed || ec) {
        set_error(error, "cTrade profile could not be deleted");
        return false;
    }
    return true;
}

std::string next_mt5_name(const std::vector<Mt5Profile>& existing) {
    for (int n = 1; n < 1000; ++n) {
        const std::string candidate = "MT5 " + std::to_string(n);
        bool used = false;
        for (const auto& p : existing) {
            if (ieq(p.name, candidate)) {
                used = true;
                break;
            }
        }
        if (!used) return candidate;
    }
    return "MT5";
}

std::string next_mt4_name(const std::vector<Mt4Profile>& existing) {
    for (int n = 1; n < 1000; ++n) {
        const std::string candidate = "MT4 " + std::to_string(n);
        bool used = false;
        for (const auto& p : existing) {
            if (ieq(p.name, candidate)) {
                used = true;
                break;
            }
        }
        if (!used) return candidate;
    }
    return "MT4";
}

std::string next_ctrade_name(const std::vector<CTradeProfile>& existing) {
    for (int n = 1; n < 1000; ++n) {
        const std::string candidate = "cTrade " + std::to_string(n);
        bool used = false;
        for (const auto& p : existing) {
            if (ieq(p.name, candidate)) {
                used = true;
                break;
            }
        }
        if (!used) return candidate;
    }
    return "cTrade";
}

} // namespace hft
