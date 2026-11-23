#include "hft/connections.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#include <dpapi.h>
#include <shlobj.h>
#endif

namespace hft {

namespace {

#ifdef _WIN32
constexpr const char* kDirName = "\\hft-platform";
constexpr const char* kFileName = "\\connections.json";
constexpr const char* kDpapiPrefix = "DPAPI|";

std::string local_appdata_path() {
    char path[MAX_PATH] = {};
    if (SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, path) != S_OK)
        return "";
    return std::string(path) + kDirName + kFileName;
}

std::string to_base64(const BYTE* data, DWORD len) {
    static const char* tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (DWORD i = 0; i < len; i += 3) {
        const std::uint32_t v = (data[i] << 16) |
            (i + 1 < len ? data[i + 1] << 8 : 0) |
            (i + 2 < len ? data[i + 2] : 0);
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += i + 1 < len ? tbl[(v >> 6) & 63] : '=';
        out += i + 2 < len ? tbl[v & 63] : '=';
    }
    return out;
}

std::string from_base64(const std::string& in) {
    static const std::string tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = 0;
    for (const char c : in) {
        if (c == '=') break;
        const std::size_t idx = tbl.find(c);
        if (idx == std::string::npos) return "";
        val = (val << 6) | static_cast<int>(idx);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((val >> bits) & 0xFF);
        }
    }
    return out;
}

std::string dpapi_protect_str(const std::string& plain) {
    if (plain.empty()) return "";
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
    in.cbData = static_cast<DWORD>(plain.size());
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"hft-platform", nullptr, nullptr, nullptr,
                          0, &out))
        return "";
    const std::string b64 = to_base64(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return std::string(kDpapiPrefix) + b64;
}

std::string dpapi_unprotect_str(const std::string& stored) {
    if (stored.rfind(kDpapiPrefix, 0) != 0) return stored; // plain passthrough
    const std::string b64 = stored.substr(std::strlen(kDpapiPrefix));
    const std::string blob = from_base64(b64);
    if (blob.empty()) return "";
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(blob.data()));
    in.cbData = static_cast<DWORD>(blob.size());
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out))
        return "";
    std::string plain(reinterpret_cast<char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return plain;
}

std::string json_escape(const std::string& s) {
    std::string out;
    for (const char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else out += c;
    }
    return out;
}

std::string json_string_field(const std::string& key, const std::string& val,
                              bool last = false) {
    std::string s = "  \"" + key + "\": \"" + json_escape(val) + "\"";
    if (!last) s += ",";
    return s + "\n";
}

std::string json_int_field(const std::string& key, int val, bool last = false) {
    std::string s = "  \"" + key + "\": " + std::to_string(val);
    if (!last) s += ",";
    return s + "\n";
}

// flat-JSON field extractor (same style as config.cpp) — returns "" if absent
std::string json_field(const std::string& body, const std::string& key) {
    const std::string pat = "\"" + key + "\":";
    const std::size_t k = body.find(pat);
    if (k == std::string::npos) return "";
    std::size_t v = k + pat.size();
    while (v < body.size() && (body[v] == ' ' || body[v] == '\t')) ++v;
    if (v >= body.size()) return "";
    if (body[v] == '"') {
        ++v;
        std::string out;
        while (v < body.size() && body[v] != '"') {
            if (body[v] == '\\' && v + 1 < body.size()) ++v;
            out += body[v++];
        }
        return out;
    }
    const std::size_t e = body.find_first_of(",}\n", v);
    return body.substr(v, e == std::string::npos ? std::string::npos : e - v);
}

int json_int_field(const std::string& body, const std::string& key, int def) {
    const std::string v = json_field(body, key);
    if (v.empty()) return def;
    return std::atoi(v.c_str());
}
#endif // _WIN32

} // namespace

std::string dpapi_protect(const std::string& plain) {
#ifdef _WIN32
    return dpapi_protect_str(plain);
#else
    return plain;
#endif
}

std::string dpapi_unprotect(const std::string& stored) {
#ifdef _WIN32
    return dpapi_unprotect_str(stored);
#else
    return stored;
#endif
}

bool connections_store_exists() {
#ifdef _WIN32
    const std::string path = local_appdata_path();
    if (path.empty()) return false;
    std::ifstream f(path);
    return static_cast<bool>(f);
#else
    return false;
#endif
}

Connections load_connections() {
    Connections c;
#ifdef _WIN32
    const std::string path = local_appdata_path();
    std::ifstream f(path);
    if (!f) return c;
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string body = ss.str();

    c.mt5.name             = json_field(body, "mt5_name");
    c.mt5.login            = json_field(body, "mt5_login");
    c.mt5.password         = dpapi_unprotect_str(json_field(body, "mt5_password"));
    c.mt5.server           = json_field(body, "mt5_server");
    c.mt5.feeder_port      = static_cast<std::uint16_t>(
        json_int_field(body, "mt5_feeder_port", c.mt5.feeder_port));
    c.mt5.executor_port    = static_cast<std::uint16_t>(
        json_int_field(body, "mt5_executor_port", c.mt5.executor_port));

    c.cfix.name            = json_field(body, "cfix_name");
    c.cfix.host            = json_field(body, "cfix_host");
    c.cfix.port_plain      = json_int_field(body, "cfix_port_plain",
                                            c.cfix.port_plain);
    c.cfix.port_ssl        = json_int_field(body, "cfix_port_ssl",
                                            c.cfix.port_ssl);
    c.cfix.use_ssl         = json_int_field(body, "cfix_use_ssl", 0) != 0;
    c.cfix.password        = dpapi_unprotect_str(json_field(body, "cfix_password"));
    c.cfix.sender_comp_id  = json_field(body, "cfix_sender_comp_id");
    c.cfix.target_comp_id  = json_field(body, "cfix_target_comp_id");
    c.cfix.sender_sub_id   = json_field(body, "cfix_sender_sub_id");

    c.hftfeed.name            = json_field(body, "hftfeed_name");
    c.hftfeed.login           = json_field(body, "hftfeed_login");
    c.hftfeed.password        = dpapi_unprotect_str(json_field(body, "hftfeed_password"));
    c.hftfeed.host            = json_field(body, "hftfeed_host");
    c.hftfeed.port            = json_int_field(body, "hftfeed_port", c.hftfeed.port);
    c.hftfeed.sender_comp_id  = json_field(body, "hftfeed_sender_comp_id");
    c.hftfeed.target_comp_id  = json_field(body, "hftfeed_target_comp_id");
    c.hftfeed.sender_sub_id   = json_field(body, "hftfeed_sender_sub_id");
    c.hftfeed.target_sub_id   = json_field(body, "hftfeed_target_sub_id");
#endif
    return c;
}

bool save_connections(const Connections& c) {
#ifdef _WIN32
    const std::string path = local_appdata_path();
    const std::size_t slash = path.find_last_of('\\');
    if (slash == std::string::npos) return false;
    const std::string dir = path.substr(0, slash);
    CreateDirectoryA(dir.c_str(), nullptr); // no-op if exists

    std::ofstream f(path);
    if (!f) return false;
    f << "{\n"
      << json_string_field("mt5_name", c.mt5.name)
      << json_string_field("mt5_login", c.mt5.login)
      << json_string_field("mt5_password",
                           dpapi_protect_str(c.mt5.password))
      << json_string_field("mt5_server", c.mt5.server)
      << json_int_field("mt5_feeder_port", c.mt5.feeder_port)
      << json_int_field("mt5_executor_port", c.mt5.executor_port)
      << json_string_field("cfix_name", c.cfix.name)
      << json_string_field("cfix_host", c.cfix.host)
      << json_int_field("cfix_port_plain", c.cfix.port_plain)
      << json_int_field("cfix_port_ssl", c.cfix.port_ssl)
      << json_int_field("cfix_use_ssl", c.cfix.use_ssl ? 1 : 0)
      << json_string_field("cfix_password",
                           dpapi_protect_str(c.cfix.password))
      << json_string_field("cfix_sender_comp_id", c.cfix.sender_comp_id)
      << json_string_field("cfix_target_comp_id", c.cfix.target_comp_id)
      << json_string_field("cfix_sender_sub_id", c.cfix.sender_sub_id)
      << json_string_field("hftfeed_name", c.hftfeed.name)
      << json_string_field("hftfeed_login", c.hftfeed.login)
      << json_string_field("hftfeed_password",
                           dpapi_protect_str(c.hftfeed.password))
      << json_string_field("hftfeed_host", c.hftfeed.host)
      << json_int_field("hftfeed_port", c.hftfeed.port)
      << json_string_field("hftfeed_sender_comp_id", c.hftfeed.sender_comp_id)
      << json_string_field("hftfeed_target_comp_id", c.hftfeed.target_comp_id)
      << json_string_field("hftfeed_sender_sub_id", c.hftfeed.sender_sub_id)
      << json_string_field("hftfeed_target_sub_id", c.hftfeed.target_sub_id,
                           true)
      << "}\n";
    return true;
#else
    (void)c;
    return false;
#endif
}

} // namespace hft
