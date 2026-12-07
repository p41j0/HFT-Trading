#pragma once
// Export an "effective" config: apply runtime overrides (strategy override +
// cFIX symbol set) onto a base config and emit ONE valid flat JSON document.
//
// Used by the UI "Export effective config" button to produce a portable,
// reproducible artifact under config/derived/ WITHOUT ever modifying the repo
// config. Pure and unit-testable (no I/O, no ImGui): the caller supplies the
// base JSON text and the override map and writes the returned string.
//
// The config format is a flat JSON object of primitive values (number or
// quoted string). Keys are unique conceptually; overrides replace the base
// value, or are appended if new.

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace hft {

// Render an override value as a JSON scalar: bare when it parses as a complete
// number, otherwise a quoted (escaped) string.
inline std::string cfg_json_scalar(std::string_view value) {
    // trim
    std::size_t a = 0, b = value.size();
    while (a < b && (value[a] == ' ' || value[a] == '\t' || value[a] == '\r' ||
                     value[a] == '\n'))
        ++a;
    while (b > a && (value[b - 1] == ' ' || value[b - 1] == '\t' ||
                     value[b - 1] == '\r' || value[b - 1] == '\n'))
        --b;
    const std::string_view t = value.substr(a, b - a);
    if (t.empty()) return "\"\"";
    // number? (full parse, finite)
    {
        std::string tmp(t);
        char* end = nullptr;
        const double d = std::strtod(tmp.c_str(), &end);
        if (end != tmp.c_str() && *end == '\0' && std::isfinite(d))
            return tmp;
    }
    // quoted string with escaping
    std::string out = "\"";
    for (const char c : t) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    out += '"';
    return out;
}

// Parse a flat JSON object into an ordered list of (key, raw-value-text). The
// raw value text keeps its original quoting (so base strings stay strings).
inline std::vector<std::pair<std::string, std::string>>
cfg_flat_pairs(std::string_view raw) {
    std::vector<std::pair<std::string, std::string>> out;
    std::size_t i = 0;
    const std::size_t n = raw.size();
    while (i < n) {
        if (raw[i] != '"') { ++i; continue; }
        std::size_t j = i + 1;
        std::string key;
        bool esc = false;
        while (j < n) {
            const char c = raw[j];
            if (esc) { key.push_back(c); esc = false; ++j; continue; }
            if (c == '\\') { esc = true; ++j; continue; }
            if (c == '"') break;
            key.push_back(c);
            ++j;
        }
        if (j >= n) break;
        std::size_t k = j + 1;
        while (k < n && (raw[k] == ' ' || raw[k] == '\t' || raw[k] == '\r' ||
                         raw[k] == '\n'))
            ++k;
        if (k >= n || raw[k] != ':') { i = j + 1; continue; }
        ++k;
        while (k < n && (raw[k] == ' ' || raw[k] == '\t' || raw[k] == '\r' ||
                         raw[k] == '\n'))
            ++k;
        // value
        if (k < n && raw[k] == '"') { // quoted string (keep quotes)
            std::size_t e = k + 1;
            bool e2 = false;
            while (e < n) {
                const char c = raw[e];
                if (e2) { e2 = false; ++e; continue; }
                if (c == '\\') { e2 = true; ++e; continue; }
                if (c == '"') { ++e; break; }
                ++e;
            }
            out.emplace_back(std::move(key), std::string(raw.substr(k, e - k)));
            i = e;
        } else { // bare token
            std::size_t e = k;
            while (e < n && raw[e] != ',' && raw[e] != '}' && raw[e] != '\n' &&
                   raw[e] != '\r')
                ++e;
            std::string v(raw.substr(k, e - k));
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t'))
                v.pop_back();
            out.emplace_back(std::move(key), std::move(v));
            i = e;
        }
    }
    return out;
}

// Merge overrides onto the base flat JSON and emit one valid object.
// `overrides` values are raw strings (number or plain text) rendered via
// cfg_json_scalar; existing keys are replaced in place, new keys appended.
inline std::string merge_config_json(
    std::string_view base_raw,
    const std::map<std::string, std::string>& overrides) {
    auto pairs = cfg_flat_pairs(base_raw);
    std::vector<bool> replaced(pairs.size(), false);
    for (std::size_t idx = 0; idx < pairs.size(); ++idx) {
        const auto it = overrides.find(pairs[idx].first);
        if (it != overrides.end()) {
            pairs[idx].second = cfg_json_scalar(it->second);
            replaced[idx] = true;
        }
    }
    // Append any override keys not already present (in map order for determinism).
    for (const auto& [k, v] : overrides) {
        bool exists = false;
        for (const auto& p : pairs)
            if (p.first == k) { exists = true; break; }
        if (!exists) pairs.emplace_back(k, cfg_json_scalar(v));
    }
    std::string out = "{\n";
    for (std::size_t idx = 0; idx < pairs.size(); ++idx) {
        out += "  \"";
        out += pairs[idx].first;
        out += "\": ";
        out += pairs[idx].second;
        if (idx + 1 < pairs.size()) out += ',';
        out += '\n';
    }
    out += "}\n";
    return out;
}

} // namespace hft
