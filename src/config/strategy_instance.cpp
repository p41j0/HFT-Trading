#include "hft/strategy_instance.hpp"
#include "hft/trading_schedule.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <vector>

namespace hft {
namespace {

struct JsonValue {
    bool        is_string = false;
    std::string text;
};

bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string trim_copy(std::string_view text) {
    while (!text.empty() && is_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && is_space(text.back())) text.remove_suffix(1);
    return std::string(text);
}

std::string lower_copy(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool set_error(std::string* error, const std::string& text) {
    if (error != nullptr) *error = text;
    return false;
}

bool ascii_printable(std::string_view text) noexcept {
    for (const unsigned char c : text) {
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

bool valid_number_token(std::string_view token) {
    if (token.empty()) return false;
    std::size_t i = 0;
    if (token[i] == '-') {
        ++i;
        if (i == token.size()) return false;
    }
    if (token[i] == '0') {
        ++i;
        if (i < token.size() && token[i] >= '0' && token[i] <= '9')
            return false;
    } else if (token[i] >= '1' && token[i] <= '9') {
        while (i < token.size() && token[i] >= '0' && token[i] <= '9')
            ++i;
    } else {
        return false;
    }
    if (i < token.size() && token[i] == '.') {
        ++i;
        const std::size_t first = i;
        while (i < token.size() && token[i] >= '0' && token[i] <= '9')
            ++i;
        if (i == first) return false;
    }
    if (i < token.size() && (token[i] == 'e' || token[i] == 'E')) {
        ++i;
        if (i < token.size() && (token[i] == '+' || token[i] == '-'))
            ++i;
        const std::size_t first = i;
        while (i < token.size() && token[i] >= '0' && token[i] <= '9')
            ++i;
        if (i == first) return false;
    }
    return i == token.size();
}

class FlatParser {
public:
    FlatParser(std::string_view text,
               std::map<std::string, JsonValue, std::less<>>& out)
        : text_(text), out_(out) {}

    bool parse(std::string* error) {
        skip_space();
        if (!take('{')) return fail(error, "expected '{'");
        skip_space();
        if (!take('}')) {
            for (;;) {
                std::string key;
                if (!parse_string(key, error)) return false;
                skip_space();
                if (!take(':')) return fail(error, "expected ':'");
                skip_space();
                JsonValue value;
                if (peek() == '"') {
                    value.is_string = true;
                    if (!parse_string(value.text, error)) return false;
                } else if (!parse_token(value.text, error)) {
                    return false;
                }
                if (!out_.emplace(std::move(key), std::move(value)).second)
                    return fail(error, "duplicate key");
                skip_space();
                if (take('}')) break;
                if (!take(',')) return fail(error, "expected ',' or '}'");
                skip_space();
                if (take(',')) return fail(error, "duplicate comma");
            }
        }
        skip_space();
        if (pos_ != text_.size()) return fail(error, "trailing data");
        return true;
    }

private:
    char peek() const noexcept {
        return pos_ < text_.size() ? text_[pos_] : '\0';
    }
    bool take(char c) noexcept {
        if (peek() != c) return false;
        ++pos_;
        return true;
    }
    void skip_space() noexcept {
        while (pos_ < text_.size() && is_space(text_[pos_])) ++pos_;
    }
    bool fail(std::string* error, const char* text) const {
        if (error != nullptr) {
            *error = std::string(text) + " at byte " +
                     std::to_string(pos_);
        }
        return false;
    }

    bool parse_string(std::string& out, std::string* error) {
        if (!take('"')) return fail(error, "expected string");
        out.clear();
        while (pos_ < text_.size()) {
            const unsigned char c =
                static_cast<unsigned char>(text_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20) return fail(error, "control byte in string");
            if (c > 0x7E) return fail(error, "non-ASCII byte in preset");
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= text_.size()) return fail(error, "truncated escape");
            const char esc = text_[pos_++];
            if (esc == '"' || esc == '\\' || esc == '/') {
                out.push_back(esc);
            } else if (esc == 'n') {
                out.push_back('\n');
            } else if (esc == 'r') {
                out.push_back('\r');
            } else if (esc == 't') {
                out.push_back('\t');
            } else {
                return fail(error, "unsupported escape");
            }
        }
        return fail(error, "unterminated string");
    }

    bool parse_token(std::string& out, std::string* error) {
        const std::size_t begin = pos_;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (is_space(c) || c == ',' || c == '}' || c == '{' ||
                c == ':' || c == '"' || c == '[' || c == ']')
                break;
            ++pos_;
        }
        if (pos_ == begin) return fail(error, "expected value");
        out.assign(text_.substr(begin, pos_ - begin));
        return true;
    }

    std::string_view text_;
    std::size_t      pos_ = 0;
    std::map<std::string, JsonValue, std::less<>>& out_;
};

bool parse_i64(std::string_view text, std::int64_t& out) noexcept {
    if (text.empty()) return false;
    const char* begin = text.data();
    const char* end = begin + text.size();
    if (*begin == '+') return false;
    const auto result = std::from_chars(begin, end, out, 10);
    return result.ec == std::errc() && result.ptr == end;
}

bool parse_u32(std::string_view text, std::uint32_t& out) noexcept {
    std::int64_t wide = 0;
    if (!parse_i64(text, wide) || wide < 0) return false;
    if (wide > 4294967295LL) return false;
    out = static_cast<std::uint32_t>(wide);
    return true;
}

bool parse_size(std::string_view text, std::size_t& out) noexcept {
    std::int64_t wide = 0;
    if (!parse_i64(text, wide) || wide < 0) return false;
    out = static_cast<std::size_t>(wide);
    return true;
}

bool parse_double(std::string_view text, double& out) noexcept {
    if (text.empty()) return false;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto result = std::from_chars(begin, end, out);
    return result.ec == std::errc() && result.ptr == end &&
           std::isfinite(out);
}

bool is_secret_key(std::string_view key) {
    const std::string k = lower_copy(key);
    // Presets are strategy parameters, never a credential store. Reject the
    // whole family (and print no value) even if a future field is added.
    if (k.find("pass") != std::string::npos) return true;
    if (k.find("secret") != std::string::npos) return true;
    if (k.find("token") != std::string::npos) return true;
    if (k.find("credential") != std::string::npos) return true;
    if (k.find("key") != std::string::npos) return true;
    if (k.find("auth") != std::string::npos) return true;
    if (k.find("login") != std::string::npos) return true;
    if (k.find("account") != std::string::npos) return true;
    if (k.find("pin") != std::string::npos) return true;
    if (k.find("cert") != std::string::npos) return true;
    return false;
}

std::string quote_json(std::string_view text) {
    std::string out;
    out.push_back('"');
    for (const unsigned char c : text) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c < 0x20) {
            char buf[8]{};
            std::snprintf(buf, sizeof(buf), "\\u%04x",
                          static_cast<unsigned>(c));
            out += buf;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
    return out;
}

std::string number_json(std::int64_t value) {
    char buf[32]{};
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    return std::string(buf, result.ptr);
}

std::string number_json(std::uint32_t value) {
    char buf[32]{};
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    return std::string(buf, result.ptr);
}

std::string number_json(std::size_t value) {
    char buf[32]{};
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    return std::string(buf, result.ptr);
}

std::string number_json(double value) {
    if (!std::isfinite(value)) return "0";
    char buf[64]{};
    const auto result = std::to_chars(buf, buf + sizeof(buf), value,
                                      std::chars_format::general, 17);
    return std::string(buf, result.ptr);
}

std::string bool_json(bool value) { return value ? "true" : "false"; }

} // namespace
} // namespace hft

namespace hft {
namespace {

using Fields = std::map<std::string, JsonValue, std::less<>>;

bool field_string(const Fields& fields, const char* key, std::string& out,
                  std::string* error) {
    const auto it = fields.find(key);
    if (it == fields.end()) return true;
    if (!it->second.is_string) {
        return set_error(error, std::string("field '") + key +
                                    "' must be a string");
    }
    out = it->second.text;
    return true;
}

bool field_i64(const Fields& fields, const char* key, std::int64_t& out,
               std::string* error) {
    const auto it = fields.find(key);
    if (it == fields.end()) return true;
    if (it->second.is_string) {
        return set_error(error, std::string("field '") + key +
                                    "' must be a number");
    }
    if (!parse_i64(it->second.text, out)) {
        return set_error(error, std::string("field '") + key +
                                    "' has an invalid integer");
    }
    return true;
}

bool field_u32(const Fields& fields, const char* key, std::uint32_t& out,
               std::string* error) {
    const auto it = fields.find(key);
    if (it == fields.end()) return true;
    if (it->second.is_string) {
        return set_error(error, std::string("field '") + key +
                                    "' must be a number");
    }
    if (!parse_u32(it->second.text, out)) {
        return set_error(error, std::string("field '") + key +
                                    "' has an invalid venue id");
    }
    return true;
}

bool field_size(const Fields& fields, const char* key, std::size_t& out,
                std::string* error) {
    const auto it = fields.find(key);
    if (it == fields.end()) return true;
    if (it->second.is_string) {
        return set_error(error, std::string("field '") + key +
                                    "' must be a number");
    }
    if (!parse_size(it->second.text, out)) {
        return set_error(error, std::string("field '") + key +
                                    "' has an invalid size");
    }
    return true;
}

bool field_double(const Fields& fields, const char* key, double& out,
                  std::string* error) {
    const auto it = fields.find(key);
    if (it == fields.end()) return true;
    if (it->second.is_string) {
        return set_error(error, std::string("field '") + key +
                                    "' must be a number");
    }
    if (!parse_double(it->second.text, out)) {
        return set_error(error, std::string("field '") + key +
                                    "' has an invalid number");
    }
    return true;
}

bool field_bool(const Fields& fields, const char* key, bool& out,
                std::string* error) {
    const auto it = fields.find(key);
    if (it == fields.end()) return true;
    if (it->second.is_string) {
        return set_error(error, std::string("field '") + key +
                                    "' must be true or false");
    }
    if (it->second.text == "true") {
        out = true;
        return true;
    }
    if (it->second.text == "false") {
        out = false;
        return true;
    }
    return set_error(error, std::string("field '") + key +
                                "' must be true or false");
}

bool parse_u32_csv(std::string_view text,
                   std::vector<std::uint32_t>& out,
                   std::string* error) {
    out.clear();
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t comma = text.find(',', start);
        const std::string_view part =
            comma == std::string_view::npos
                ? text.substr(start)
                : text.substr(start, comma - start);
        const std::string item = trim_copy(part);
        if (!item.empty()) {
            std::uint32_t id = 0;
            const auto result = std::from_chars(
                item.data(), item.data() + item.size(), id, 10);
            if (result.ec != std::errc() ||
                result.ptr != item.data() + item.size() || id == 0 ||
                id > 1000000u) {
                return set_error(error, "invalid venue id list");
            }
            if (std::find(out.begin(), out.end(), id) != out.end())
                return set_error(error, "duplicate venue id");
            out.push_back(id);
        }
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return true;
}

std::string u32_csv(const std::vector<std::uint32_t>& ids) {
    std::string csv;
    for (const std::uint32_t id : ids) {
        if (!csv.empty()) csv.push_back(',');
        csv += std::to_string(id);
    }
    return csv;
}

bool simple_text(std::string_view text, std::size_t max_len) noexcept {
    if (text.empty() || text.size() > max_len) return false;
    for (const unsigned char c : text) {
        const bool ok =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

bool symbol_text(std::string_view text) noexcept {
    if (text.empty() || text.size() > 15) return false;
    for (const unsigned char c : text) {
        const bool ok =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
            c == '#';
        if (!ok) return false;
    }
    return true;
}

bool strategy_known(std::string_view text) noexcept {
    return text == "momentum" || text == "meanrev" || text == "leadlag" ||
           text == "leadlag_persistence" || text == "rangefade" ||
           text == "microrev" || text == "vwaprev" || text == "imbalance" ||
           text == "ml_alpha" || text == "twoleg" || text == "hidden";
}

bool is_known_field(std::string_view key) noexcept {
    return key == "schema" || key == "instance" || key == "strategy" ||
           key == "symbol" || key == "group" || key == "scheduler" ||
           key == "state" || key == "fast_venue" || key == "slow_venue" ||
           key == "legb_venue" || key == "trade_venue" ||
           key == "fast_venues" || key == "signal_venues" ||
           key == "point_px" || key == "min_gap_points" ||
           key == "max_spread_points" || key == "lot" ||
           key == "exit_dev_points" || key == "exit_mode" ||
           key == "combined_target_points" || key == "leg_tp_points" ||
           key == "leg_sl_points" || key == "pair_tp_money" ||
           key == "pair_sl_money" || key == "signal_mode" ||
           key == "commission_points" || key == "window" ||
           key == "confirm_ticks" || key == "persist_prints" ||
           key == "persist_window_ms" || key == "quote_max_age_ms" ||
           key == "slippage_buffer_points" || key == "lead_decay_points" ||
           key == "band_points" ||
           key == "min_div_points" || key == "imbalance_threshold" ||
           key == "contract_size" || key == "microprice" ||
           key == "model_path";
}

} // namespace

const char* instance_state_name(InstanceState state) noexcept {
    switch (state) {
        case InstanceState::Running: return "running";
        case InstanceState::Paused:  return "paused";
        case InstanceState::Stopped: return "stopped";
    }
    return "stopped";
}

bool parse_instance_state(std::string_view text,
                          InstanceState& out) noexcept {
    const std::string value = lower_copy(trim_copy(text));
    if (value == "running") {
        out = InstanceState::Running;
        return true;
    }
    if (value == "paused") {
        out = InstanceState::Paused;
        return true;
    }
    if (value == "stopped") {
        out = InstanceState::Stopped;
        return true;
    }
    return false;
}

bool InstancePreset::can_rebuild_live() const noexcept {
    return strategy == "momentum" || strategy == "meanrev" ||
           strategy == "leadlag" || strategy == "leadlag_persistence" ||
           strategy == "rangefade" || strategy == "microrev" ||
           strategy == "vwaprev" || strategy == "imbalance" ||
           strategy == "ml_alpha";
}

bool InstancePreset::parse_json(std::string_view text,
                                InstancePreset& out,
                                std::string* error) {
    out = InstancePreset{};
    if (text.size() > kMaxFileBytes)
        return set_error(error, "preset larger than 64 KiB");
    if (text.find('\0') != std::string_view::npos)
        return set_error(error, "preset contains a NUL byte");
    Fields fields;
    FlatParser parser(text, fields);
    if (!parser.parse(error)) return false;

    for (const auto& item : fields) {
        if (is_known_field(item.first)) continue;
        if (is_secret_key(item.first))
            return set_error(error, "preset contains a credential-like key");
        return set_error(error, "unknown preset field '" + item.first + "'");
    }

    std::uint32_t schema = 0;
    if (!field_u32(fields, "schema", schema, error)) return false;
    out.schema = schema;
    if (!field_string(fields, "instance", out.instance, error)) return false;
    if (!field_string(fields, "strategy", out.strategy, error)) return false;
    if (!field_string(fields, "symbol", out.symbol, error)) return false;
    if (!field_string(fields, "group", out.group, error)) return false;
    if (!field_string(fields, "scheduler", out.scheduler, error)) return false;
    if (!field_string(fields, "state", out.state, error)) return false;
    std::string fast_ids;
    std::string signal_ids;
    if (!field_string(fields, "fast_venues", fast_ids, error)) return false;
    if (!field_string(fields, "signal_venues", signal_ids, error))
        return false;
    if (!fast_ids.empty() &&
        !parse_u32_csv(fast_ids, out.fast_venues, error))
        return false;
    if (!signal_ids.empty() &&
        !parse_u32_csv(signal_ids, out.signal_venues, error))
        return false;
    if (!field_u32(fields, "fast_venue", out.fast_venue, error)) return false;
    if (!field_u32(fields, "slow_venue", out.slow_venue, error)) return false;
    if (!field_u32(fields, "legb_venue", out.legb_venue, error)) return false;
    if (!field_u32(fields, "trade_venue", out.trade_venue, error)) return false;
    if (!field_i64(fields, "point_px", out.point_px, error)) return false;
    if (!field_i64(fields, "min_gap_points", out.min_gap_points, error))
        return false;
    if (!field_i64(fields, "max_spread_points", out.max_spread_points, error))
        return false;
    if (!field_i64(fields, "lot", out.lot, error)) return false;
    if (!field_i64(fields, "exit_dev_points", out.exit_dev_points, error))
        return false;
    if (!field_string(fields, "exit_mode", out.exit_mode, error)) return false;
    if (!field_i64(fields, "combined_target_points",
                   out.combined_target_points, error))
        return false;
    if (!field_i64(fields, "leg_tp_points", out.leg_tp_points, error))
        return false;
    if (!field_i64(fields, "leg_sl_points", out.leg_sl_points, error))
        return false;
    if (!field_double(fields, "pair_tp_money", out.pair_tp_money, error))
        return false;
    if (!field_double(fields, "pair_sl_money", out.pair_sl_money, error))
        return false;
    std::int64_t signal_mode = out.signal_mode;
    if (!field_i64(fields, "signal_mode", signal_mode, error)) return false;
    if (signal_mode < -2147483648LL || signal_mode > 2147483647LL)
        return set_error(error, "signal_mode out of range");
    out.signal_mode = static_cast<int>(signal_mode);
    if (!field_double(fields, "commission_points", out.commission_points, error))
        return false;
    std::int64_t window = static_cast<std::int64_t>(out.window);
    if (!field_i64(fields, "window", window, error)) return false;
    if (window < 0)
        return set_error(error, "window must not be negative");
    out.window = static_cast<std::size_t>(window);
    std::int64_t confirm = out.confirm_ticks;
    if (!field_i64(fields, "confirm_ticks", confirm, error)) return false;
    if (confirm < -2147483648LL || confirm > 2147483647LL)
        return set_error(error, "confirm_ticks out of range");
    out.confirm_ticks = static_cast<int>(confirm);
    std::int64_t persist_prints = out.persist_prints;
    if (!field_i64(fields, "persist_prints", persist_prints, error))
        return false;
    if (persist_prints < -2147483648LL || persist_prints > 2147483647LL)
        return set_error(error, "persist_prints out of range");
    out.persist_prints = static_cast<int>(persist_prints);
    std::int64_t persist_window_ms = out.persist_window_ms;
    if (!field_i64(fields, "persist_window_ms", persist_window_ms, error))
        return false;
    if (persist_window_ms < -2147483648LL ||
        persist_window_ms > 2147483647LL)
        return set_error(error, "persist_window_ms out of range");
    out.persist_window_ms = static_cast<int>(persist_window_ms);
    std::int64_t quote_max_age_ms = out.quote_max_age_ms;
    if (!field_i64(fields, "quote_max_age_ms", quote_max_age_ms, error))
        return false;
    if (quote_max_age_ms < -2147483648LL ||
        quote_max_age_ms > 2147483647LL)
        return set_error(error, "quote_max_age_ms out of range");
    out.quote_max_age_ms = static_cast<int>(quote_max_age_ms);
    if (!field_double(fields, "slippage_buffer_points",
                      out.slippage_buffer_points, error))
        return false;
    if (!field_double(fields, "lead_decay_points", out.lead_decay_points,
                      error))
        return false;
    if (!field_i64(fields, "band_points", out.band_points, error)) return false;
    if (!field_i64(fields, "min_div_points", out.min_div_points, error))
        return false;
    if (!field_double(fields, "imbalance_threshold",
                      out.imbalance_threshold, error))
        return false;
    if (!field_double(fields, "contract_size", out.contract_size, error))
        return false;
    if (!field_bool(fields, "microprice", out.microprice, error)) return false;
    if (!field_string(fields, "model_path", out.model_path, error)) return false;

    return out.validate(error);
}

std::string InstancePreset::to_json() const {
    std::string out;
    out += "{\n";
    out += "  \"schema\": " + number_json(schema) + ",\n";
    out += "  \"instance\": " + quote_json(instance) + ",\n";
    out += "  \"strategy\": " + quote_json(strategy) + ",\n";
    out += "  \"symbol\": " + quote_json(symbol) + ",\n";
    out += "  \"group\": " + quote_json(group) + ",\n";
    out += "  \"scheduler\": " + quote_json(scheduler) + ",\n";
    out += "  \"state\": " + quote_json(state) + ",\n";
    out += "  \"fast_venue\": " + number_json(fast_venue) + ",\n";
    out += "  \"slow_venue\": " + number_json(slow_venue) + ",\n";
    out += "  \"legb_venue\": " + number_json(legb_venue) + ",\n";
    out += "  \"trade_venue\": " + number_json(trade_venue) + ",\n";
    out += "  \"fast_venues\": " + quote_json(u32_csv(fast_venues)) + ",\n";
    out += "  \"signal_venues\": " + quote_json(u32_csv(signal_venues)) + ",\n";
    out += "  \"point_px\": " + number_json(point_px) + ",\n";
    out += "  \"min_gap_points\": " + number_json(min_gap_points) + ",\n";
    out += "  \"max_spread_points\": " + number_json(max_spread_points) + ",\n";
    out += "  \"lot\": " + number_json(lot) + ",\n";
    out += "  \"exit_dev_points\": " + number_json(exit_dev_points) + ",\n";
    out += "  \"exit_mode\": " + quote_json(exit_mode) + ",\n";
    out += "  \"combined_target_points\": " +
           number_json(combined_target_points) + ",\n";
    out += "  \"leg_tp_points\": " + number_json(leg_tp_points) + ",\n";
    out += "  \"leg_sl_points\": " + number_json(leg_sl_points) + ",\n";
    out += "  \"pair_tp_money\": " + number_json(pair_tp_money) + ",\n";
    out += "  \"pair_sl_money\": " + number_json(pair_sl_money) + ",\n";
    out += "  \"signal_mode\": " + number_json(static_cast<std::int64_t>(signal_mode)) + ",\n";
    out += "  \"commission_points\": " + number_json(commission_points) + ",\n";
    out += "  \"window\": " + number_json(window) + ",\n";
    out += "  \"confirm_ticks\": " + number_json(static_cast<std::int64_t>(confirm_ticks)) + ",\n";
    out += "  \"persist_prints\": " + number_json(static_cast<std::int64_t>(persist_prints)) + ",\n";
    out += "  \"persist_window_ms\": " + number_json(static_cast<std::int64_t>(persist_window_ms)) + ",\n";
    out += "  \"quote_max_age_ms\": " + number_json(static_cast<std::int64_t>(quote_max_age_ms)) + ",\n";
    out += "  \"slippage_buffer_points\": " + number_json(slippage_buffer_points) + ",\n";
    out += "  \"lead_decay_points\": " + number_json(lead_decay_points) + ",\n";
    out += "  \"band_points\": " + number_json(band_points) + ",\n";
    out += "  \"min_div_points\": " + number_json(min_div_points) + ",\n";
    out += "  \"imbalance_threshold\": " + number_json(imbalance_threshold) + ",\n";
    out += "  \"contract_size\": " + number_json(contract_size) + ",\n";
    out += "  \"microprice\": " + bool_json(microprice) + ",\n";
    out += "  \"model_path\": " + quote_json(model_path) + "\n";
    out += "}\n";
    return out;
}

bool InstancePreset::validate(std::string* error) {
    auto bad = [&](const std::string& text) {
        return set_error(error, text);
    };
    if (schema != kSchema)
        return bad("unsupported preset schema");
    if (!instance_name_valid(instance))
        return bad("invalid instance name");
    if (!strategy_known(strategy))
        return bad("unsupported strategy '" + strategy + "'");
    if (!symbol_text(symbol))
        return bad("invalid symbol");
    if (!simple_text(group, 7))
        return bad("invalid group");
    if (scheduler.empty()) scheduler = "global";
    if (scheduler != "global" &&
        !schedule_profile_name_valid(scheduler))
        return bad("unsupported scheduler link '" + scheduler + "'");
    InstanceState parsed_state{};
    if (!parse_instance_state(state, parsed_state))
        return bad("invalid state");
    state = instance_state_name(parsed_state);
    if (trade_venue == 0 || trade_venue > 1000000u)
        return bad("trade_venue must be 1..1000000");
    if (fast_venue > 1000000u || slow_venue > 1000000u ||
        legb_venue > 1000000u)
        return bad("venue id must be 1..1000000");
    if (strategy == "momentum" || strategy == "leadlag") {
        if (fast_venue == 0 || slow_venue == 0)
            return bad("fast_venue and slow_venue are required");
    }
    if (strategy == "twoleg") {
        if (slow_venue == 0 || legb_venue == 0)
            return bad("slow_venue and legb_venue are required");
    }
    if (strategy == "hidden") {
        if (fast_venue == 0 || slow_venue == 0 || legb_venue == 0)
            return bad("fast, primary and hedge venue are required");
    }
    if (fast_venues.size() > 16 || signal_venues.size() > 16)
        return bad("too many venue references");
    const auto venue_list_ok = [](const std::vector<std::uint32_t>& ids) {
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (ids[i] == 0 || ids[i] > 1000000u) return false;
            for (std::size_t j = i + 1; j < ids.size(); ++j)
                if (ids[i] == ids[j]) return false;
        }
        return true;
    };
    if (!venue_list_ok(fast_venues) || !venue_list_ok(signal_venues))
        return bad("invalid venue reference list");
    if (point_px <= 0 || point_px > 1000000000LL)
        return bad("point_px must be 1..1000000000");
    if (min_gap_points < 0 || min_gap_points > 1000000000LL)
        return bad("min_gap_points out of range");
    if (max_spread_points < 0 || max_spread_points > 1000000000LL)
        return bad("max_spread_points out of range");
    if (lot <= 0 || lot > 100000000LL)
        return bad("lot out of range");
    if (exit_dev_points < 0 || exit_dev_points > 1000000000LL)
        return bad("exit_dev_points out of range");
    if (exit_mode != "tpsl" && exit_mode != "combined_gap" &&
        exit_mode != "at_mean" && exit_mode != "momentum")
        return bad("unsupported exit_mode '" + exit_mode + "'");
    if (combined_target_points < 0 ||
        combined_target_points > 1000000000LL)
        return bad("combined_target_points out of range");
    if (leg_tp_points < 0 || leg_tp_points > 1000000000LL ||
        leg_sl_points < 0 || leg_sl_points > 1000000000LL)
        return bad("leg take-profit/stop-loss out of range");
    if (!std::isfinite(pair_tp_money) || pair_tp_money < 0.0 ||
        pair_tp_money > 1e12 ||
        !std::isfinite(pair_sl_money) || pair_sl_money < 0.0 ||
        pair_sl_money > 1e12)
        return bad("pair money exit out of range");
    if (signal_mode < 0 || signal_mode > 1)
        return bad("signal_mode must be 0 or 1");
    if (!std::isfinite(commission_points) || commission_points < 0.0 ||
        commission_points > 1000000.0)
        return bad("commission_points out of range");
    if (window == 0 || window > 1000000)
        return bad("window must be 1..1000000");
    if (confirm_ticks < 0 || confirm_ticks > 1000000)
        return bad("confirm_ticks out of range");
    if (persist_prints < 1 || persist_prints > 20)
        return bad("persist_prints must be 1..20");
    if (persist_window_ms < 50 || persist_window_ms > 5000)
        return bad("persist_window_ms must be 50..5000");
    if (quote_max_age_ms < 10 || quote_max_age_ms > 5000)
        return bad("quote_max_age_ms must be 10..5000");
    if (!std::isfinite(slippage_buffer_points) ||
        slippage_buffer_points < 0.0 || slippage_buffer_points > 10000.0)
        return bad("slippage_buffer_points out of range");
    if (!std::isfinite(lead_decay_points) || lead_decay_points < 0.0 ||
        lead_decay_points > 100000.0)
        return bad("lead_decay_points out of range");
    if (band_points < 0 || band_points > 1000000000LL)
        return bad("band_points out of range");
    if (min_div_points < 0 || min_div_points > 1000000000LL)
        return bad("min_div_points out of range");
    if (!std::isfinite(imbalance_threshold) ||
        imbalance_threshold < 0.0 || imbalance_threshold > 1.0)
        return bad("imbalance_threshold must be 0..1");
    if (strategy == "imbalance" && imbalance_threshold <= 0.0)
        return bad("imbalance_threshold must be > 0");
    if (!std::isfinite(contract_size) || contract_size <= 0.0 ||
        contract_size > 1e12)
        return bad("contract_size out of range");
    if (!model_path.empty()) {
        if (model_path.size() > 240 || !ascii_printable(model_path) ||
            model_path.find("..") != std::string::npos ||
            model_path.front() == '/' || model_path.front() == '\\' ||
            model_path.find(':') != std::string::npos)
            return bad("model_path must be a relative ASCII path");
    }
    if (strategy == "ml_alpha" && model_path.empty())
        return bad("model_path is required for ml_alpha");
    return true;
}

bool InstancePreset::load_file(const std::string& path,
                               std::string* error) {
    if (path.empty()) return set_error(error, "preset path is empty");
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return set_error(error, "cannot open preset '" + path + "'");
    const std::streamoff size = in.tellg();
    if (size <= 0) return set_error(error, "preset is empty");
    if (size > static_cast<std::streamoff>(kMaxFileBytes))
        return set_error(error, "preset larger than 64 KiB");
    in.seekg(0, std::ios::beg);
    std::string text(static_cast<std::size_t>(size), '\0');
    if (!in.read(text.data(), size))
        return set_error(error, "cannot read preset '" + path + "'");
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF)
        text.erase(0, 3);
    InstancePreset parsed;
    if (!parse_json(text, parsed, error)) return false;
    *this = std::move(parsed);
    return true;
}

bool InstancePreset::save_file(const std::string& path,
                               std::string* error) const {
    if (path.empty()) return set_error(error, "preset path is empty");
    InstancePreset checked = *this;
    if (!checked.validate(error)) return false;
    const std::string body = checked.to_json();
    const std::string temp_path = path + ".tmp";
    std::error_code ec;
    const std::filesystem::path target(path);
    const std::filesystem::path parent = target.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec && !std::filesystem::exists(parent))
            return set_error(error, "cannot create preset directory");
    }
    {
        std::ofstream out(temp_path,
                          std::ios::binary | std::ios::trunc);
        if (!out)
            return set_error(error, "cannot open preset temp file");
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        out.flush();
        if (!out)
            return set_error(error, "cannot write preset temp file");
    }
    InstancePreset readback;
    std::string read_error;
    if (!readback.load_file(temp_path, &read_error)) {
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        return set_error(error, "preset readback failed: " + read_error);
    }
    if (readback.to_json() != body) {
        std::error_code ignored;
        std::filesystem::remove(temp_path, ignored);
        return set_error(error, "preset readback mismatch");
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
        return set_error(error, "cannot commit preset file");
    }
    return true;
}

bool instance_name_valid(std::string_view name) noexcept {
    if (name.empty() || name.size() > 47) return false;
    if (name.front() == '/' || name.back() == '/') return false;
    if (name.find("..") != std::string_view::npos) return false;
    std::size_t slashes = 0;
    for (const unsigned char c : name) {
        if (c == '/') {
            ++slashes;
            if (slashes > 1) return false;
            continue;
        }
        const bool ok =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    const std::size_t slash = name.find('/');
    if (slash != std::string_view::npos) {
        if (slash == 0 || slash + 1 >= name.size()) return false;
    }
    return true;
}

std::string instance_file_stem(std::string_view name) {
    std::string stem;
    stem.reserve(name.size());
    for (const unsigned char c : name) {
        const bool keep =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        stem.push_back(keep ? static_cast<char>(c) : '_');
    }
    if (stem.empty() || stem == "." || stem == "..") stem = "instance";
    if (stem.front() == '.') stem.insert(stem.begin(), '_');
    if (stem.size() > 80) stem.resize(80);
    return stem;
}

std::string instance_preset_filename(std::string_view name) {
    return instance_file_stem(name) + ".preset";
}

std::string instance_preset_path(std::string_view dir,
                                 std::string_view name) {
    const std::string file = instance_preset_filename(name);
    if (dir.empty()) return file;
    return (std::filesystem::path(std::string(dir)) / file).string();
}

bool StrategyInstance::start(Nanos now) noexcept {
    if (state_ != InstanceState::Stopped) return false;
    state_ = InstanceState::Running;
    state_since_ns_ = now;
    started_ns_ = now;
    preset_.state = "running";
    return true;
}

bool StrategyInstance::pause(Nanos now) noexcept {
    if (state_ != InstanceState::Running) return false;
    state_ = InstanceState::Paused;
    state_since_ns_ = now;
    preset_.state = "paused";
    return true;
}

bool StrategyInstance::resume(Nanos now) noexcept {
    if (state_ != InstanceState::Paused) return false;
    state_ = InstanceState::Running;
    state_since_ns_ = now;
    preset_.state = "running";
    return true;
}

bool StrategyInstance::stop(Nanos now) noexcept {
    if (state_ == InstanceState::Stopped) return false;
    state_ = InstanceState::Stopped;
    state_since_ns_ = now;
    started_ns_ = 0;
    preset_.state = "stopped";
    return true;
}

StrategyInstance* StrategyInstanceRegistry::add(InstancePreset preset,
                                                 Nanos now,
                                                 std::string* error) {
    if (!preset.validate(error)) return nullptr;
    if (find(preset.instance) != nullptr) {
        set_error(error, "instance '" + preset.instance + "' already exists");
        return nullptr;
    }
    auto item = std::unique_ptr<StrategyInstance>(
        new StrategyInstance(std::move(preset)));
    StrategyInstance* raw = item.get();
    raw->state_since_ns_ = now;
    items_.push_back(std::move(item));
    return raw;
}

StrategyInstance* StrategyInstanceRegistry::find(
    std::string_view name) noexcept {
    for (auto& item : items_)
        if (item->name() == name) return item.get();
    return nullptr;
}

const StrategyInstance* StrategyInstanceRegistry::find(
    std::string_view name) const noexcept {
    for (const auto& item : items_)
        if (item->name() == name) return item.get();
    return nullptr;
}

bool StrategyInstanceRegistry::remove(std::string_view name) noexcept {
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        if ((*it)->name() == name) {
            items_.erase(it);
            return true;
        }
    }
    return false;
}

StrategyInstance* StrategyInstanceRegistry::clone(
    std::string_view source, std::string new_name, Nanos now,
    std::string* error) {
    const StrategyInstance* src = find(source);
    if (src == nullptr) {
        set_error(error, "unknown instance '" + std::string(source) + "'");
        return nullptr;
    }
    InstancePreset preset = src->preset();
    preset.instance = std::move(new_name);
    preset.state = "stopped";
    const std::size_t slash = preset.instance.rfind('/');
    if (slash != std::string::npos && slash + 1 < preset.instance.size())
        preset.group = preset.instance.substr(slash + 1);
    return add(std::move(preset), now, error);
}

std::vector<StrategyInstance*> StrategyInstanceRegistry::instances() noexcept {
    std::vector<StrategyInstance*> out;
    out.reserve(items_.size());
    for (auto& item : items_) out.push_back(item.get());
    return out;
}

std::vector<const StrategyInstance*> StrategyInstanceRegistry::instances()
    const noexcept {
    std::vector<const StrategyInstance*> out;
    out.reserve(items_.size());
    for (const auto& item : items_) out.push_back(item.get());
    return out;
}

std::size_t StrategyInstanceRegistry::count_state(
    InstanceState state) const noexcept {
    std::size_t count = 0;
    for (const auto& item : items_)
        if (item->state() == state) ++count;
    return count;
}

} // namespace hft
