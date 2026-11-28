#include "hft/execution_policy.hpp"

#include "hft/config.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

namespace hft {
namespace {

constexpr std::size_t kCommentMax = 31;
constexpr std::uint32_t kDeviationMax = 10000;
constexpr std::uint32_t kTtlMaxMs = 86400000;
constexpr std::uint64_t kMagicMax = 4294967295ULL;

std::string trim_copy(const std::string& s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string lower_copy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string prefixed(std::string_view prefix, const char* key) {
    std::string out(prefix);
    out += key;
    return out;
}

bool present(const std::string& raw, std::string_view prefix,
             const char* key) {
    const std::string missing = "@missing-exec@";
    if (!prefix.empty() &&
        lookup_str(raw, prefixed(prefix, key), missing) != missing)
        return true;
    return lookup_str(raw, key, missing) != missing;
}

std::string pick(const std::string& raw, std::string_view prefix,
                 const char* key, const std::string& def) {
    const std::string missing = "@missing-exec@";
    if (!prefix.empty()) {
        const std::string local =
            lookup_str(raw, prefixed(prefix, key), missing);
        if (local != missing) return local;
    }
    const std::string global = lookup_str(raw, key, missing);
    return global == missing ? def : global;
}

bool parse_unsigned(const std::string& text, std::uint64_t max_v,
                    std::uint64_t& out) {
    const std::string t = trim_copy(text);
    if (t.empty() || t[0] == '-') return false;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(t.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || v > max_v) return false;
    out = static_cast<std::uint64_t>(v);
    return true;
}

bool parse_bool_text(const std::string& text, bool& out) {
    const std::string t = lower_copy(trim_copy(text));
    if (t == "1" || t == "true" || t == "yes" || t == "on") {
        out = true;
        return true;
    }
    if (t == "0" || t == "false" || t == "no" || t == "off") {
        out = false;
        return true;
    }
    return false;
}

} // namespace

const char* fill_policy_name(FillPolicy p) noexcept {
    switch (p) {
        case FillPolicy::Fok: return "fok";
        case FillPolicy::Ioc: return "ioc";
        case FillPolicy::Return: return "return";
        case FillPolicy::Auto: break;
    }
    return "auto";
}

bool parse_fill_policy(std::string_view text, FillPolicy& out) noexcept {
    const std::string t = lower_copy(trim_copy(std::string(text)));
    if (t.empty() || t == "auto") { out = FillPolicy::Auto; return true; }
    if (t == "fok") { out = FillPolicy::Fok; return true; }
    if (t == "ioc") { out = FillPolicy::Ioc; return true; }
    if (t == "return") { out = FillPolicy::Return; return true; }
    return false;
}

bool execution_policy_valid(const ExecutionPolicy& policy,
                            std::string* error) {
    if (policy.comment.size() > kCommentMax) {
        if (error != nullptr)
            *error = "exec_comment must be at most 31 characters";
        return false;
    }
    for (unsigned char c : policy.comment) {
        if (c < 32 || c > 126 || c == '|') {
            if (error != nullptr)
                *error = "exec_comment must be printable ASCII without '|'";
            return false;
        }
    }
    if (policy.deviation_points > kDeviationMax) {
        if (error != nullptr)
            *error = "exec_deviation_points must be 0..10000";
        return false;
    }
    if (policy.pending_ttl_ms > kTtlMaxMs) {
        if (error != nullptr)
            *error = "exec_pending_ttl_ms must be 0..86400000";
        return false;
    }
    const std::string open = lower_copy(trim_copy(policy.open_type));
    if (open != "market" && open != "limit" && open != "stop" &&
        open != "postonly") {
        if (error != nullptr)
            *error = "exec_open_type must be market|limit|stop|postonly";
        return false;
    }
    if (!std::isfinite(policy.open_offset_points) ||
        policy.open_offset_points < 0.0 ||
        policy.open_offset_points > 1000000.0) {
        if (error != nullptr)
            *error = "exec_open_offset_points must be >= 0";
        return false;
    }
    return true;
}

bool load_execution_policy(const std::string& raw, std::string_view prefix,
                           const ExecutionPolicy& base,
                           ExecutionPolicy& out, std::string* error) {
    if (error != nullptr) error->clear();
    ExecutionPolicy c = base;
    bool any = false;

    const auto seen = [&](const char* key) {
        const bool p = present(raw, prefix, key);
        if (p) any = true;
        return p;
    };

    if (seen("exec_magic")) {
        std::uint64_t v = 0;
        if (!parse_unsigned(
                pick(raw, prefix, "exec_magic", "0"), kMagicMax, v)) {
            if (error != nullptr)
                *error = "exec_magic must be 0..4294967295";
            return false;
        }
        c.magic = static_cast<std::uint32_t>(v);
    }
    if (seen("exec_comment"))
        c.comment = trim_copy(pick(raw, prefix, "exec_comment", ""));
    if (seen("exec_fill")) {
        if (!parse_fill_policy(
                pick(raw, prefix, "exec_fill", "auto"), c.fill)) {
            if (error != nullptr)
                *error = "exec_fill must be auto|fok|ioc|return";
            return false;
        }
    }
    if (seen("exec_deviation_points")) {
        std::uint64_t v = 0;
        if (!parse_unsigned(
                pick(raw, prefix, "exec_deviation_points", "0"),
                kDeviationMax, v)) {
            if (error != nullptr)
                *error = "exec_deviation_points must be 0..10000";
            return false;
        }
        c.deviation_points = static_cast<std::uint32_t>(v);
    }
    if (seen("exec_pending_ttl_ms")) {
        std::uint64_t v = 0;
        if (!parse_unsigned(
                pick(raw, prefix, "exec_pending_ttl_ms", "0"),
                kTtlMaxMs, v)) {
            if (error != nullptr)
                *error = "exec_pending_ttl_ms must be 0..86400000";
            return false;
        }
        c.pending_ttl_ms = static_cast<std::uint32_t>(v);
    }
    if (seen("exec_open_type")) {
        c.open_type = lower_copy(trim_copy(
            pick(raw, prefix, "exec_open_type", c.open_type)));
        if (c.open_type != "market" && c.open_type != "limit" &&
            c.open_type != "stop" && c.open_type != "postonly") {
            if (error != nullptr)
                *error = "exec_open_type must be market|limit|stop|postonly";
            return false;
        }
    }
    if (seen("exec_open_offset_points")) {
        std::uint64_t v = 0;
        if (!parse_unsigned(
                pick(raw, prefix, "exec_open_offset_points", "0"),
                1000000, v)) {
            if (error != nullptr)
                *error = "exec_open_offset_points must be an integer >= 0";
            return false;
        }
        c.open_offset_points = static_cast<double>(v);
    }
    if (seen("exec_close_type")) {
        const std::string close_type = lower_copy(trim_copy(
            pick(raw, prefix, "exec_close_type", "market")));
        if (close_type != "market") {
            if (error != nullptr)
                *error = "exec_close_type only accepts market: a pending "
                         "opposite order opens a new hedging position";
            return false;
        }
    }
    if (seen("exec_placed")) {
        const std::string placed = lower_copy(trim_copy(
            pick(raw, prefix, "exec_placed", "expert")));
        if (placed != "expert" && placed != "auto" && placed != "any") {
            if (error != nullptr)
                *error = "exec_placed manual unsupported: MT5 always "
                         "reports Expert";
            return false;
        }
    }
    if (seen("exec_ignore_wrong_side")) {
        bool v = false;
        if (!parse_bool_text(
                pick(raw, prefix, "exec_ignore_wrong_side", "0"), v)) {
            if (error != nullptr)
                *error = "exec_ignore_wrong_side must be 0 or 1";
            return false;
        }
        if (v) {
            if (error != nullptr)
                *error = "exec_ignore_wrong_side not applicable: entries "
                         "are only sent when flat";
            return false;
        }
    }

    if (!execution_policy_valid(c, error)) return false;
    if (any) c.enabled = true;
    out = c;
    return true;
}

void apply_execution_policy(const ExecutionPolicy& policy, OrderRequest& o) {
    if (!policy.enabled) return;
    o.magic = policy.magic;
    std::strncpy(o.comment, policy.comment.c_str(), sizeof(o.comment) - 1);
    o.comment[sizeof(o.comment) - 1] = '\0';
    o.fill_policy = policy.fill;
    o.deviation_points = policy.deviation_points;
    o.pending_ttl_ms =
        o.type == OrderType::Market ? 0 : policy.pending_ttl_ms;
    o.policy_set = true;
}

} // namespace hft
