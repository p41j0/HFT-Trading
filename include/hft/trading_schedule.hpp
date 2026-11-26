#pragma once
// Trading schedule: UTC working-hours window, weekday mask and manual
// news/event blackout windows. Entries are gated; exits and risk
// management keep running. Header-only and allocation-free so the hot path
// can call state_at() without touching the heap.

#include "hft/types.hpp"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>

namespace hft {

constexpr std::uint32_t kScheduleWeekdays = 0x1Fu; // Mon..Fri
constexpr std::uint32_t kScheduleAllDays  = 0x7Fu; // Mon..Sun

enum class ScheduleState : std::int32_t {
    Disabled  = 0,
    Open      = 1,
    Closed    = 2,
    Blackout  = 3,
    Invalid   = 4,
};

struct NewsWindow {
    Nanos start_ns = 0;
    Nanos end_ns   = 0;
};

struct ScheduleConfig {
    static constexpr std::uint32_t kMaxNews = 16;

    bool          enabled = false;
    bool          valid   = true;
    int           start_min = 0; // minutes of day, UTC; inclusive
    int           end_min   = 0; // minutes of day, UTC; exclusive
    std::uint32_t days_mask = kScheduleWeekdays;
    std::uint32_t news_count = 0;
    NewsWindow    news[kMaxNews]{};
};

inline std::string_view schedule_trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}

inline bool schedule_parse_hhmm(std::string_view s, int& out) {
    s = schedule_trim(s);
    if (s.size() != 5 || s[2] != ':') return false;
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9' ||
        s[3] < '0' || s[3] > '9' || s[4] < '0' || s[4] > '9')
        return false;
    const int h = (s[0] - '0') * 10 + (s[1] - '0');
    const int m = (s[3] - '0') * 10 + (s[4] - '0');
    if (h > 23 || m > 59) return false;
    out = h * 60 + m;
    return true;
}

inline char schedule_lower(char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

inline bool schedule_day_index(std::string_view t, int& day) {
    while (!t.empty() && t.front() == ' ') t.remove_prefix(1);
    while (!t.empty() && t.back() == ' ') t.remove_suffix(1);
    if (t.size() == 1 && t[0] >= '1' && t[0] <= '7') {
        day = t[0] - '1';
        return true;
    }
    if (t.size() != 3) return false;
    char a = schedule_lower(t[0]);
    char b = schedule_lower(t[1]);
    char c = schedule_lower(t[2]);
    if (a == 'm' && b == 'o' && c == 'n') { day = 0; return true; }
    if (a == 't' && b == 'u' && c == 'e') { day = 1; return true; }
    if (a == 'w' && b == 'e' && c == 'd') { day = 2; return true; }
    if (a == 't' && b == 'h' && c == 'u') { day = 3; return true; }
    if (a == 'f' && b == 'r' && c == 'i') { day = 4; return true; }
    if (a == 's' && b == 'a' && c == 't') { day = 5; return true; }
    if (a == 's' && b == 'u' && c == 'n') { day = 6; return true; }
    return false;
}

// "Mon,Tue,Wed,Thu,Fri", "1-5", "Sat,Sun", "*" or "" (weekdays).
inline std::uint32_t schedule_parse_days(std::string_view csv, bool& ok) {
    ok = true;
    csv = schedule_trim(csv);
    if (csv.empty()) return kScheduleWeekdays;
    if (csv == "*") return kScheduleAllDays;

    std::uint32_t mask = 0;
    while (!csv.empty()) {
        const std::size_t comma = csv.find(',');
        std::string_view token = comma == std::string_view::npos
                                        ? csv
                                        : csv.substr(0, comma);
        token = schedule_trim(token);
        if (token.empty()) {
            ok = false;
            return 0;
        }
        if (token == "*") {
            mask = kScheduleAllDays;
        } else {
            const std::size_t dash = token.find('-');
            if (dash == std::string_view::npos) {
                int d = 0;
                if (!schedule_day_index(token, d)) {
                    ok = false;
                    return 0;
                }
                mask |= (1u << d);
            } else {
                int a = 0;
                int b = 0;
                if (!schedule_day_index(token.substr(0, dash), a) ||
                    !schedule_day_index(token.substr(dash + 1), b)) {
                    ok = false;
                    return 0;
                }
                int d = a;
                for (;;) {
                    mask |= (1u << d);
                    if (d == b) break;
                    d = (d + 1) % 7;
                }
            }
        }
        if (comma == std::string_view::npos) break;
        csv.remove_prefix(comma + 1);
    }
    if (mask == 0) ok = false;
    return mask;
}

inline std::time_t schedule_timegm(std::tm* tm) {
#ifdef _WIN32
    return _mkgmtime(tm);
#else
    return timegm(tm);
#endif
}

inline std::tm schedule_gmtime(std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    return tm;
}

// UTC ISO-8601 "YYYY-MM-DDTHH:MMZ" or "YYYY-MM-DDTHH:MM:SSZ". No zone offsets.
inline bool schedule_parse_utc_ns(std::string_view s, Nanos& out) {
    s = schedule_trim(s);
    if (s.size() != 17 && s.size() != 20) return false;
    if (s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != ' '))
        return false;
    if (s[13] != ':') return false;
    if (s.size() == 17) {
        if (s[16] != 'Z' && s[16] != 'z') return false;
    } else {
        if (s[16] != ':' || (s[19] != 'Z' && s[19] != 'z')) return false;
    }
    for (std::size_t i : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15}) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    if (s.size() == 20 && (s[17] < '0' || s[17] > '9' || s[18] < '0' ||
                           s[18] > '9'))
        return false;

    const int year = (s[0] - '0') * 1000 + (s[1] - '0') * 100 +
                     (s[2] - '0') * 10 + (s[3] - '0');
    const int month = (s[5] - '0') * 10 + (s[6] - '0');
    const int day = (s[8] - '0') * 10 + (s[9] - '0');
    const int hour = (s[11] - '0') * 10 + (s[12] - '0');
    const int minute = (s[14] - '0') * 10 + (s[15] - '0');
    const int second = s.size() == 20 ? (s[17] - '0') * 10 + (s[18] - '0') : 0;
    if (year < 1970 || year > 2100 || month < 1 || month > 12 || day < 1 ||
        day > 31 || hour > 23 || minute > 59 || second > 59)
        return false;

    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    tm.tm_isdst = 0;
    const std::time_t t = schedule_timegm(&tm);
    if (t == static_cast<std::time_t>(-1)) return false;
    const std::tm back = schedule_gmtime(t);
    // Compare against the original fields: timegm/_mkgmtime normalizes the
    // input tm (e.g. Feb 30 -> Mar 2), so comparing tm to itself is a no-op.
    if (back.tm_year != year - 1900 || back.tm_mon != month - 1 ||
        back.tm_mday != day || back.tm_hour != hour ||
        back.tm_min != minute || back.tm_sec != second)
        return false;
    out = static_cast<Nanos>(t) * 1000000000LL;
    return true;
}

inline ScheduleConfig schedule_from_strings(
    bool enabled, std::string_view start_utc, std::string_view end_utc,
    std::string_view days, std::string_view news_blackouts) {
    ScheduleConfig c{};
    c.enabled = enabled;
    if (!enabled) return c;

    if (!schedule_parse_hhmm(start_utc, c.start_min) ||
        !schedule_parse_hhmm(end_utc, c.end_min)) {
        c.valid = false;
        return c;
    }
    bool days_ok = true;
    c.days_mask = schedule_parse_days(days, days_ok);
    if (!days_ok) {
        c.valid = false;
        return c;
    }

    std::string_view rest = schedule_trim(news_blackouts);
    while (!rest.empty()) {
        const std::size_t semi = rest.find(';');
        std::string_view win = semi == std::string_view::npos
                                  ? rest
                                  : rest.substr(0, semi);
        win = schedule_trim(win);
        if (!win.empty()) {
            const std::size_t slash = win.find('/');
            if (slash == std::string_view::npos ||
                c.news_count >= ScheduleConfig::kMaxNews) {
                c.valid = false;
                return c;
            }
            NewsWindow nw{};
            if (!schedule_parse_utc_ns(win.substr(0, slash), nw.start_ns) ||
                !schedule_parse_utc_ns(win.substr(slash + 1), nw.end_ns) ||
                nw.end_ns <= nw.start_ns) {
                c.valid = false;
                return c;
            }
            c.news[c.news_count++] = nw;
        }
        if (semi == std::string_view::npos) break;
        rest.remove_prefix(semi + 1);
    }
    return c;
}

inline bool schedule_day_allowed(std::uint32_t mask, int day) {
    return day >= 0 && day < 7 && ((mask >> day) & 1u) != 0;
}

inline bool schedule_window_open(const ScheduleConfig& c, int day, int minute) {
    if (c.start_min == c.end_min) return schedule_day_allowed(c.days_mask, day);
    if (c.start_min < c.end_min) {
        return schedule_day_allowed(c.days_mask, day) &&
               minute >= c.start_min && minute < c.end_min;
    }
    const int prev = (day + 6) % 7;
    return (schedule_day_allowed(c.days_mask, day) && minute >= c.start_min) ||
           (schedule_day_allowed(c.days_mask, prev) && minute < c.end_min);
}

inline ScheduleState schedule_state_at(const ScheduleConfig& c, Nanos now) {
    if (!c.enabled) return ScheduleState::Disabled;
    if (!c.valid || now <= 0) return ScheduleState::Invalid;
    for (std::uint32_t i = 0; i < c.news_count; ++i) {
        if (now >= c.news[i].start_ns && now < c.news[i].end_ns)
            return ScheduleState::Blackout;
    }
    const std::time_t secs = static_cast<std::time_t>(now / 1000000000LL);
    const std::tm tm = schedule_gmtime(secs);
    const int minute = tm.tm_hour * 60 + tm.tm_min;
    const int day = (tm.tm_wday + 6) % 7;
    return schedule_window_open(c, day, minute) ? ScheduleState::Open
                                                 : ScheduleState::Closed;
}

inline bool schedule_entries_open(const ScheduleConfig& c, Nanos now) {
    return schedule_state_at(c, now) == ScheduleState::Open;
}

inline const char* schedule_state_text(ScheduleState s) {
    switch (s) {
        case ScheduleState::Open: return "OPEN";
        case ScheduleState::Closed: return "CLOSED";
        case ScheduleState::Blackout: return "NEWS BLACKOUT";
        case ScheduleState::Invalid: return "INVALID";
        default: return "DISABLED";
    }
}

// First boundary where the gate changes state. Minute resolution for
// working hours; news boundaries are exact.
inline Nanos schedule_next_change_ns(const ScheduleConfig& c, Nanos now) {
    if (!c.enabled || !c.valid) return 0;
    const ScheduleState cur = schedule_state_at(c, now);
    Nanos best = 0;
    const auto consider = [&](Nanos t) {
        if (t > now && schedule_state_at(c, t) != cur &&
            (best == 0 || t < best))
            best = t;
    };
    for (std::uint32_t i = 0; i < c.news_count; ++i) {
        consider(c.news[i].start_ns);
        consider(c.news[i].end_ns);
    }
    constexpr Nanos kMinute = 60000000000LL;
    Nanos t = (now / kMinute + 1) * kMinute;
    for (int i = 0; i < 8 * 24 * 60; ++i) {
        if (schedule_state_at(c, t) != cur) {
            if (best == 0 || t < best) best = t;
            break;
        }
        t += kMinute;
    }
    return best;
}

} // namespace hft
