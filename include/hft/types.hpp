#pragma once
// Common primitive types shared across all components.
//
// Fixed-point money types (exact, deterministic — no float drift):
//   Px   — price scaled 1e-8  (1.08455 -> 1084550000; XAUUSD 2650.15 OK)
//   Lots — volume in micro-lots scaled 1e-2 (0.01 lot -> 1, 1 lot -> 100)
// HOT-PATH TYPES ARE FIXED-SIZE PODs: no std::string, no heap allocation.
// Parsers produce Px directly from decimal wire strings WITHOUT strtod.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

namespace hft {

// Nanoseconds since epoch (UTC).
using Nanos = std::int64_t;

inline Nanos now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

constexpr std::int64_t PX_SCALE  = 100000000LL; // 1e-8 price granularity
constexpr std::int64_t LOT_SCALE = 100LL;         // micro-lots (1e-2 lot)

using Px   = std::int64_t;
using Lots = std::int64_t;

// Exact decimal-string -> Px (truncates silently beyond 8 fraction digits;
// wire prices never carry more). No floating point anywhere.
inline Px parse_px(const char* s, std::size_t len) noexcept {
    bool neg = false;
    std::size_t i = 0;
    if (i < len && (s[i] == '+' || s[i] == '-')) {
        neg = s[i] == '-';
        ++i;
    }
    Px intpart = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        intpart = intpart * 10 + (s[i] - '0');
        ++i;
    }
    Px frac = 0;
    int digits = 0;
    if (i < len && s[i] == '.') {
        ++i;
        while (i < len && s[i] >= '0' && s[i] <= '9' && digits < 8) {
            frac = frac * 10 + (s[i] - '0');
            ++digits;
            ++i;
        }
        while (i < len && s[i] >= '0' && s[i] <= '9') ++i; // beyond 8: skip
    }
    for (int d = digits; d < 8; ++d) frac *= 10;
    const Px v = intpart * PX_SCALE + frac;
    return neg ? -v : v;
}

inline Px parse_px(const std::string& s) noexcept {
    return parse_px(s.data(), s.size());
}

// Exact decimal-string -> Lots (micro-lots @ 1e-2). Fraction digits beyond
// 2 must be trailing zeros or the value is not representable — callers that
// need the distinction re-parse with this bool overload. No floating point.
inline bool parse_lots(const char* s, std::size_t len, Lots& out) noexcept {
    bool neg = false;
    std::size_t i = 0;
    if (i < len && (s[i] == '+' || s[i] == '-')) {
        neg = s[i] == '-';
        ++i;
    }
    Lots intpart = 0;
    bool any     = false;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        intpart = intpart * 10 + (s[i] - '0');
        any = true;
        ++i;
    }
    Lots frac = 0;
    int digits = 0;
    bool overflow_tail = false;
    if (i < len && s[i] == '.') {
        ++i;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            if (digits < 2) {
                frac = frac * 10 + (s[i] - '0');
                ++digits;
            } else if (s[i] != '0') {
                overflow_tail = true; // sub-micro-lot precision: reject
            }
            ++i;
        }
    }
    if (!any || overflow_tail) return false;
    for (int d = digits; d < 2; ++d) frac *= 10;
    const Lots v = intpart * LOT_SCALE + frac;
    out = neg ? -v : v;
    return true;
}

inline bool parse_lots(const std::string& s, Lots& out) noexcept {
    return parse_lots(s.data(), s.size(), out);
}

// Lenient variant for wire input we control ("0.01", "1.00"): never fails,
// sub-micro tails are truncated (they cannot come from our own EA protocol).
inline Lots parse_lots_lenient(const std::string& s) noexcept {
    Lots v = 0;
    parse_lots(s, v);
    return v;
}

// Px -> printable decimal string (trailing zeros trimmed).
inline std::string px_to_string(Px v) {
    const bool neg = v < 0;
    const Px   a   = neg ? -v : v;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%s%lld.%08lld", neg ? "-" : "",
                  static_cast<long long>(a / PX_SCALE),
                  static_cast<long long>(a % PX_SCALE));
    std::string s(buf);
    while (s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
    if (s == "-0") s = "0";
    return s;
}

// Lots -> printable lots string ("0.01", "1.00", "-0.01").
inline std::string lots_to_string(Lots micro) {
    const bool neg = micro < 0;
    const Lots a   = neg ? -micro : micro;
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%s%lld.%02lld", neg ? "-" : "",
                  static_cast<long long>(a / LOT_SCALE),
                  static_cast<long long>(a % LOT_SCALE));
    return buf;
}

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

// Fixed-size tick record pushed from the feed thread into the trading thread.
struct TickData {
    Nanos         receive_ts_ns  = 0;  // stamped on arrival (NIC / recv)
    Nanos         exchange_ts_ns = 0;  // exchange timestamp from the feed
    std::uint32_t venue_id       = 0;
    std::uint32_t seq_no         = 0;  // per-venue sequence, for gap detection
    char          symbol[12]     = {}; // "EURUSD"
    Px            bid            = 0;
    Px            ask            = 0;
    double        bid_size       = 0.0;
    double        ask_size       = 0.0;
    // L2-derived top-of-book metrics (0 = feed supplied no depth/sizes)
    Px            micro_price    = 0;
    float         imbalance      = 0.0f;
};
static_assert(sizeof(TickData) <= 128, "keep ticks cache-friendly");

// Symbol compare that never reads past the fixed-size buffers.
inline bool symbol_eq(const char (&a)[12], const char* b) noexcept {
    for (int i = 0; i < 12; ++i) {
        if (a[i] != b[i]) return false;
        if (a[i] == '\0') return true;
    }
    return true;
}

} // namespace hft
