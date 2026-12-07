#pragma once
// cFIX symbol-set override (UI editor <-> engine), runtime-only.
//
// The repo config is never modified: the Connections UI writes this INI to the
// state dir and passes --cfix-symbols=<path> at START. The engine applies it
// AFTER loading the config but BEFORE building symbol engines, so `symbols`,
// `cfix_symbol` (index-aligned SecurityIDs) and the per-symbol economics
// (<SYM>.point / contract_size / venue_contract_sizes / max_spread_points) are
// replaced by the operator's set for that run.
//
// File format (one symbol per line, '#' comments, '|' separated):
//   SYMBOL | SECURITY_ID | POINT | CONTRACT_SIZE | MAX_SPREAD_PTS
// e.g.
//   XAUUSD | 41  | 0.01    | 100   | 150
//   EURUSD | 1   | 0.00001 | 100000| 150
// Whitespace around fields is trimmed. POINT and CONTRACT_SIZE are required and
// positive; MAX_SPREAD_PTS may be 0 (inherit). This mirrors the config keys so
// the engine merge is a straight substitution.

#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace hft {

struct CfixSymbolRow {
    std::string name;                 // base symbol, e.g. "EURUSD"
    std::string security_id;          // numeric FIX SecurityID (tag 55)
    double      point        = 0.0;   // price increment, > 0
    double      contract_size = 0.0;  // lot<->notional, > 0
    double      max_spread_points = 0.0; // 0 = inherit
};

inline std::string_view cfix_trim(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r'))
        --b;
    return s.substr(a, b - a);
}

// Parse the override text. Returns false with `error` on the first bad line.
inline bool parse_cfix_symbols(std::string_view text,
                               std::vector<CfixSymbolRow>& out,
                               std::string* error = nullptr) {
    out.clear();
    const auto fail = [&](std::size_t line_no, const std::string& msg) {
        if (error != nullptr)
            *error = "line " + std::to_string(line_no) + ": " + msg;
        return false;
    };
    std::size_t line_no = 0;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(pos, nl - pos);
        pos = nl + 1;
        ++line_no;
        line = cfix_trim(line);
        if (line.empty() || line.front() == '#') {
            if (nl == text.size()) break;
            continue;
        }
        // Split on '|'
        std::vector<std::string_view> f;
        std::size_t s = 0;
        while (true) {
            const std::size_t bar = line.find('|', s);
            if (bar == std::string_view::npos) {
                f.push_back(cfix_trim(line.substr(s)));
                break;
            }
            f.push_back(cfix_trim(line.substr(s, bar - s)));
            s = bar + 1;
        }
        if (f.size() < 4)
            return fail(line_no, "need SYMBOL|SECID|POINT|CONTRACT");
        CfixSymbolRow r;
        r.name = std::string(f[0]);
        r.security_id = std::string(f[1]);
        if (r.name.empty()) return fail(line_no, "empty symbol");
        for (char c : r.name)
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' ||
                  c == '+' || c == '#'))
                return fail(line_no, "symbol has unsupported characters");
        if (r.security_id.empty())
            return fail(line_no, "empty security id");
        for (char c : r.security_id)
            if (c < '0' || c > '9')
                return fail(line_no, "security id must be numeric");
        const auto parse_d = [](std::string_view sv, double& out) {
            if (sv.empty()) return false;
            std::string tmp(sv);
            char* end = nullptr;
            out = std::strtod(tmp.c_str(), &end);
            return end != tmp.c_str() && *end == '\0';
        };
        if (!parse_d(f[2], r.point))
            return fail(line_no, "point is not a number");
        if (!parse_d(f[3], r.contract_size))
            return fail(line_no, "contract_size is not a number");
        if (f.size() >= 5 && !cfix_trim(f[4]).empty() &&
            !parse_d(f[4], r.max_spread_points))
            return fail(line_no, "max_spread_points is not a number");
        if (!(r.point > 0.0) || r.point > 1.0)
            return fail(line_no, "point must be > 0 and <= 1");
        if (!(r.contract_size > 0.0) || r.contract_size > 1e12)
            return fail(line_no, "contract_size must be > 0 and <= 1e12");
        if (r.max_spread_points < 0.0)
            return fail(line_no, "max_spread_points must be >= 0");
        out.push_back(std::move(r));
        if (nl == text.size()) break;
    }
    if (out.empty()) {
        if (error != nullptr) *error = "no symbols";
        return false;
    }
    return true;
}

// Render rows back to the INI text the UI saves (header comment + rows).
inline std::string render_cfix_symbols(const std::vector<CfixSymbolRow>& rows) {
    std::string s =
        "# cFIX symbol override (UI -> engine, --cfix-symbols). Runtime only.\n"
        "# SYMBOL|SECURITY_ID|POINT|CONTRACT_SIZE|MAX_SPREAD_PTS\n";
    for (const auto& r : rows) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s|%s|%.10g|%.10g|%.10g\n",
                      r.name.c_str(), r.security_id.c_str(), r.point,
                      r.contract_size, r.max_spread_points);
        s += buf;
    }
    return s;
}

} // namespace hft
