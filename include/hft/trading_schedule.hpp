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
constexpr std::uint32_t kScheduleMaxHolidays = 64;
constexpr std::size_t   kScheduleMaxProfiles = 8;
constexpr std::size_t   kScheduleProfileNameMax = 15;

// Named schedule profile id used by one processor tab. "global" is the
// built-in process-wide profile; anything else must be declared under
// schedule_profiles and is resolved fail-closed at startup.
inline bool schedule_profile_name_valid(std::string_view name) noexcept {
    if (name.empty() || name.size() > kScheduleProfileNameMax) return false;
    if (name == "global") return false;
    const char first = name.front();
    if (!((first >= 'A' && first <= 'Z') ||
          (first >= 'a' && first <= 'z')))
        return false;
    for (const char ch : name) {
        const bool ok =
            (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

enum class ScheduleState : std::int32_t {
    Disabled  = 0,
    Open      = 1,
    Closed    = 2,
    Blackout  = 3,
    Invalid   = 4,
    Holiday   = 5,
};

// S22 calendar zone. Working hours and date-only holidays are wall-clock
// values in this zone; news blackouts stay absolute UTC timestamps.
enum class ScheduleZone : std::int32_t {
    Utc     = 0,
    NewYork = 1,
    London  = 2,
};

struct HolidayDay {
    std::int32_t year  = 0; // 0 = every year, otherwise 1970..2100
    std::int32_t month = 0; // 1..12
    std::int32_t day   = 0; // 1..31
};

struct NewsWindow {
    Nanos start_ns = 0;
    Nanos end_ns   = 0;
};

struct ScheduleConfig {
    static constexpr std::uint32_t kMaxNews = 16;

    bool          enabled = false;
    bool          valid   = true;
    int           start_min = 0; // minutes of day, local zone; inclusive
    int           end_min   = 0; // minutes of day, local zone; exclusive
    std::uint32_t days_mask = kScheduleWeekdays;
    std::uint32_t news_count = 0;
    NewsWindow    news[kMaxNews]{};
    // S22: wall-clock zone for start/end/days and date holidays, with
    // automatic DST. News windows remain absolute UTC.
    ScheduleZone  zone = ScheduleZone::Utc;
    std::uint32_t holiday_count = 0;
    HolidayDay     holidays[kScheduleMaxHolidays]{};
    // S22: flatten once when this profile leaves OPEN. Global profile mirrors
    // the legacy schedule_close_all key; named profiles use schedule.<n>.close_all.
    bool          close_all = false;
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

// S22: calendar helpers shared by config parsing and the entry gate.
inline bool schedule_is_leap_year(int year) noexcept {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

inline int schedule_days_in_month(int year, int month) noexcept {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30,
                                      31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 0;
    if (month == 2 && schedule_is_leap_year(year)) return 29;
    return kDays[month - 1];
}

inline const char* schedule_zone_text(ScheduleZone zone) noexcept {
    switch (zone) {
        case ScheduleZone::NewYork: return "America/New_York";
        case ScheduleZone::London:  return "Europe/London";
        default:                    return "UTC";
    }
}

inline bool schedule_parse_zone(std::string_view text,
                                ScheduleZone& out) noexcept {
    text = schedule_trim(text);
    if (text.empty() || text == "UTC" || text == "Etc/UTC" || text == "GMT") {
        out = ScheduleZone::Utc;
        return true;
    }
    if (text == "America/New_York" || text == "US/Eastern" ||
        text == "New_York" || text == "EST" || text == "EDT") {
        out = ScheduleZone::NewYork;
        return true;
    }
    if (text == "Europe/London" || text == "London" ||
        text == "GB" || text == "GMT/BST" || text == "BST") {
        out = ScheduleZone::London;
        return true;
    }
    return false;
}

inline int schedule_weekday_of(int year, int month, int day) noexcept {
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon  = month - 1;
    tm.tm_mday = day;
    const std::time_t t = schedule_timegm(&tm);
    if (t == static_cast<std::time_t>(-1)) return -1;
    return schedule_gmtime(t).tm_wday; // 0 = Sunday
}

inline int schedule_nth_weekday(int year, int month, int weekday,
                                int n) noexcept {
    const int first = schedule_weekday_of(year, month, 1);
    if (first < 0 || weekday < 0 || weekday > 6 || n < 1) return 0;
    return 1 + ((weekday - first + 7) % 7) + (n - 1) * 7;
}

inline int schedule_last_weekday(int year, int month,
                                 int weekday) noexcept {
    const int last = schedule_days_in_month(year, month);
    const int wd = schedule_weekday_of(year, month, last);
    if (last <= 0 || wd < 0) return 0;
    return last - ((wd - weekday + 7) % 7);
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

// Minutes to add to UTC to get wall-clock time in the selected zone.
// New York (US rules since 2007) and London (EU rules) use the current
// transition rules, not a per-year table; schedules are minute resolution.
inline int schedule_zone_offset_min(ScheduleZone zone, Nanos now) noexcept {
    if (zone == ScheduleZone::Utc || now <= 0) return 0;
    const std::time_t secs =
        static_cast<std::time_t>(now / 1000000000LL);
    const std::tm utc = schedule_gmtime(secs);
    const int year = utc.tm_year + 1900;
    if (zone == ScheduleZone::NewYork) {
        const int start_day = schedule_nth_weekday(year, 3, 0, 2);
        const int end_day = schedule_nth_weekday(year, 11, 0, 1);
        std::tm a{};
        a.tm_year = year - 1900;
        a.tm_mon = 2;
        a.tm_mday = start_day;
        a.tm_hour = 7;
        const std::time_t start = schedule_timegm(&a);
        std::tm b{};
        b.tm_year = year - 1900;
        b.tm_mon = 10;
        b.tm_mday = end_day;
        b.tm_hour = 6;
        const std::time_t end = schedule_timegm(&b);
        if (secs >= start && secs < end) return -240; // EDT
        return -300; // EST
    }
    if (zone == ScheduleZone::London) {
        const int start_day = schedule_last_weekday(year, 3, 0);
        const int end_day = schedule_last_weekday(year, 10, 0);
        std::tm a{};
        a.tm_year = year - 1900;
        a.tm_mon = 2;
        a.tm_mday = start_day;
        a.tm_hour = 1;
        const std::time_t start = schedule_timegm(&a);
        std::tm b{};
        b.tm_year = year - 1900;
        b.tm_mon = 9;
        b.tm_mday = end_day;
        b.tm_hour = 1;
        const std::time_t end = schedule_timegm(&b);
        if (secs >= start && secs < end) return 60; // BST
        return 0; // GMT
    }
    return 0;
}

inline std::tm schedule_local_tm(const ScheduleConfig& c, Nanos now) {
    const std::time_t secs = static_cast<std::time_t>(now / 1000000000LL);
    return schedule_gmtime(secs +
                           static_cast<std::time_t>(
                               schedule_zone_offset_min(c.zone, now)) *
                               60);
}

inline bool schedule_holiday_date_valid(int year, int month, int day) noexcept {
    const int probe = year == 0 ? 2000 : year;
    if (year != 0 && (year < 1970 || year > 2100)) return false;
    return month >= 1 && month <= 12 && day >= 1 &&
           day <= schedule_days_in_month(probe, month);
}

// 0 or YYYYMMDD style day used by the additive UI schedule blobs.
inline std::int32_t schedule_holiday_encode(const HolidayDay& h) noexcept {
    if (!schedule_holiday_date_valid(h.year, h.month, h.day)) return 0;
    return h.year * 10000 + h.month * 100 + h.day;
}

inline bool schedule_holiday_decode(std::int32_t value,
                                    HolidayDay& out) noexcept {
    if (value <= 0) return false;
    const int year = value / 10000;
    const int month = (value / 100) % 100;
    const int day = value % 100;
    if (!schedule_holiday_date_valid(year, month, day)) return false;
    out = HolidayDay{year, month, day};
    return true;
}

inline bool schedule_parse_holiday_day(std::string_view text,
                                      HolidayDay& out) noexcept {
    text = schedule_trim(text);
    HolidayDay h{};
    if (text.size() == 5) {
        if (text[2] != '-') return false;
        for (std::size_t i : {0, 1, 3, 4})
            if (text[i] < '0' || text[i] > '9') return false;
        h.year = 0;
        h.month = (text[0] - '0') * 10 + (text[1] - '0');
        h.day = (text[3] - '0') * 10 + (text[4] - '0');
        if (h.month == 2 && h.day == 29) {
            out = h;
            return true;
        }
    } else if (text.size() == 10) {
        if (text[4] != '-' || text[7] != '-') return false;
        for (std::size_t i : {0, 1, 2, 3, 5, 6, 8, 9})
            if (text[i] < '0' || text[i] > '9') return false;
        h.year = (text[0] - '0') * 1000 + (text[1] - '0') * 100 +
                 (text[2] - '0') * 10 + (text[3] - '0');
        h.month = (text[5] - '0') * 10 + (text[6] - '0');
        h.day = (text[8] - '0') * 10 + (text[9] - '0');
        if (h.year < 1970 || h.year > 2100) return false;
    } else {
        return false;
    }
    const int year = h.year == 0 ? 2000 : h.year;
    if (h.month < 1 || h.month > 12 || h.day < 1 ||
        h.day > schedule_days_in_month(year, h.month))
        return false;
    out = h;
    return true;
}

inline bool schedule_parse_holidays(std::string_view csv,
                                   ScheduleConfig& c) noexcept {
    c.holiday_count = 0;
    std::string_view rest = schedule_trim(csv);
    while (!rest.empty() && c.holiday_count < kScheduleMaxHolidays) {
        const std::size_t sep = rest.find_first_of(",; ");
        std::string_view token = sep == std::string_view::npos
                                     ? rest
                                     : rest.substr(0, sep);
        token = schedule_trim(token);
        if (!token.empty()) {
            HolidayDay h{};
            if (!schedule_parse_holiday_day(token, h)) return false;
            bool duplicate = false;
            for (std::uint32_t i = 0; i < c.holiday_count; ++i)
                if (c.holidays[i].year == h.year &&
                    c.holidays[i].month == h.month &&
                    c.holidays[i].day == h.day) {
                    duplicate = true;
                    break;
                }
            if (!duplicate)
                c.holidays[c.holiday_count++] = h;
        }
        if (sep == std::string_view::npos) break;
        rest.remove_prefix(sep + 1);
    }
    return schedule_trim(rest).empty() ||
           c.holiday_count < kScheduleMaxHolidays;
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

// S22 variant: zone and holiday dates are parsed even when the gate is
// disabled, so a typo fails --check-config instead of silently disappearing.
inline ScheduleConfig schedule_from_strings_ex(
    bool enabled, std::string_view start_utc, std::string_view end_utc,
    std::string_view days, std::string_view news_blackouts,
    std::string_view zone, std::string_view holidays) {
    ScheduleConfig c{};
    c.enabled = enabled;
    if (enabled) {
        c = schedule_from_strings(true, start_utc, end_utc, days,
                                  news_blackouts);
        if (!c.valid) return c;
    } else {
        // Keep the intended window visible in the editor even while the gate
        // is off. Malformed optional hours are ignored until the operator
        // enables the profile, which then re-validates this full struct.
        int start_min = 0;
        int end_min = 0;
        if (schedule_parse_hhmm(start_utc, start_min) &&
            schedule_parse_hhmm(end_utc, end_min)) {
            c.start_min = start_min;
            c.end_min = end_min;
        }
        bool days_ok = true;
        const std::uint32_t mask = schedule_parse_days(days, days_ok);
        if (days_ok && mask != 0) c.days_mask = mask;
    }
    ScheduleZone parsed_zone = ScheduleZone::Utc;
    if (!schedule_parse_zone(zone, parsed_zone)) {
        c.valid = false;
        return c;
    }
    c.zone = parsed_zone;
    ScheduleConfig dates{};
    if (!schedule_parse_holidays(holidays, dates)) {
        c.valid = false;
        return c;
    }
    c.holiday_count = dates.holiday_count;
    for (std::uint32_t i = 0; i < dates.holiday_count; ++i)
        c.holidays[i] = dates.holidays[i];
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

inline bool schedule_is_holiday(const ScheduleConfig& c,
                               const std::tm& local) noexcept {
    const int year = local.tm_year + 1900;
    const int month = local.tm_mon + 1;
    const int day = local.tm_mday;
    for (std::uint32_t i = 0; i < c.holiday_count; ++i) {
        const HolidayDay& h = c.holidays[i];
        if (h.month == month && h.day == day &&
            (h.year == 0 || h.year == year))
            return true;
    }
    return false;
}

inline ScheduleState schedule_state_at(const ScheduleConfig& c, Nanos now) {
    if (!c.enabled) return ScheduleState::Disabled;
    if (!c.valid || now <= 0) return ScheduleState::Invalid;
    for (std::uint32_t i = 0; i < c.news_count; ++i) {
        if (now >= c.news[i].start_ns && now < c.news[i].end_ns)
            return ScheduleState::Blackout;
    }
    const std::tm local = schedule_local_tm(c, now);
    if (schedule_is_holiday(c, local)) return ScheduleState::Holiday;
    const int minute = local.tm_hour * 60 + local.tm_min;
    const int day = (local.tm_wday + 6) % 7;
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
        case ScheduleState::Holiday: return "HOLIDAY";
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
