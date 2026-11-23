#include "hft/market_data.hpp"

#include <cstdlib>
#include <cstring>
#include <ctime>

namespace hft {
namespace {

double parse_double(const char* s, std::size_t len) noexcept {
    char buf[64];
    const std::size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
    for (std::size_t i = 0; i < n; ++i) buf[i] = s[i];
    buf[n] = '\0';
    return std::strtod(buf, nullptr);
}

// "YYYYMMDD-HH:MM:SS[.mmm]" -> Nanos (UTC).
Nanos parse_fix_timestamp(const char* s, std::size_t len) noexcept {
    if (len < 17) return 0;
    const auto num = [s](int off, int n) {
        int v = 0;
        for (int i = 0; i < n; ++i) v = v * 10 + (s[off + i] - '0');
        return v;
    };
    std::tm t{};
    t.tm_year = num(0, 4) - 1900;
    t.tm_mon  = num(4, 2) - 1;
    t.tm_mday = num(6, 2);
    t.tm_hour = num(9, 2);
    t.tm_min  = num(12, 2);
    t.tm_sec  = num(15, 2);
    const std::time_t epoch =
#ifdef _WIN32
        _mkgmtime(&t);
#else
        timegm(&t);
#endif
    Nanos ns = static_cast<Nanos>(epoch) * 1000000000LL;
    if (len >= 21 && s[17] == '.') {
        const int ms = (s[18] - '0') * 100 + (s[19] - '0') * 10 + (s[20] - '0');
        ns += ms * 1000000LL;
    }
    return ns;
}

// "YYYYMMDD" (tag 272) + "HH:MM:SS[.mmm]" (tag 273) -> Nanos (UTC).
// hftfeed splits the entry timestamp across two tags inside each group entry.
Nanos parse_fix_date_time(const char* date, const char* tstr, std::size_t tlen) noexcept {
    if (std::strlen(date) != 8 || tlen < 8) return 0;
    char buf[32];
    std::memcpy(buf, date, 8);
    buf[8] = '-';
    const std::size_t n = tlen < sizeof(buf) - 10 ? tlen : sizeof(buf) - 10;
    std::memcpy(buf + 9, tstr, n);
    buf[9 + n] = '\0';
    return parse_fix_timestamp(buf, 9 + n);
}

} // namespace

FixMarketDataParser::Result FixMarketDataParser::parse(const char* data, std::size_t len,
                                                       std::uint32_t venue_id) noexcept {
    Result r;
    TickData& t     = r.tick;
    t.venue_id      = venue_id;
    t.receive_ts_ns = now_ns();
    t.seq_no        = ++seq_;

    bool has_symbol = false;
    bool has_bid    = false;
    bool has_ask    = false;
    int  md_type    = -1;      // current 269= MDEntryType (0=bid, 1=offer)
    int  md_action  = 0;       // 279= MDUpdateAction (0 new,1 change,2 delete)
    Px   cur_px     = 0;
    double cur_size = 0.0;
    bool cur_open   = false;
    char md_date[10] = {};     // current 272= MDEntryDate

    const auto flush_entry = [&]() {
        if (!cur_open) return;
        if (r.depth_count < sizeof(r.depth) / sizeof(r.depth[0])) {
            DepthUpdate u{};
            u.side = (md_type == 0) ? Side::Buy : Side::Sell;
            u.action = md_action == 1 ? MdUpdateAction::Change
                     : (md_action == 2 ? MdUpdateAction::Delete
                                       : MdUpdateAction::New);
            u.price = cur_px;
            u.size  = cur_size;
            r.depth[r.depth_count++] = u;
        }
        cur_open = false;
    };

    const char* p   = data;
    const char* end = data + len;
    while (p < end) {
        const char* eq = static_cast<const char*>(
            std::memchr(p, '=', static_cast<std::size_t>(end - p)));
        if (!eq) break;

        int  tag    = 0;
        bool tag_ok = true;
        for (const char* q = p; q < eq; ++q) {
            if (*q < '0' || *q > '9') {
                tag_ok = false;
                break;
            }
            tag = tag * 10 + (*q - '0');
        }

        const char* val = eq + 1;
        const char* soh = static_cast<const char*>(
            std::memchr(val, '\x01', static_cast<std::size_t>(end - val)));
        const std::size_t vlen = soh ? static_cast<std::size_t>(soh - val)
                                     : static_cast<std::size_t>(end - val);

        if (tag_ok) {
            switch (tag) {
                case 55: { // Symbol
                    const std::size_t n =
                        vlen < sizeof(t.symbol) - 1 ? vlen : sizeof(t.symbol) - 1;
                    std::memcpy(t.symbol, val, n);
                    t.symbol[n] = '\0';
                    has_symbol  = true;
                    break;
                }
                case 132: t.bid = parse_px(val, vlen); has_bid = true; break;
                case 133: t.ask = parse_px(val, vlen); has_ask = true; break;
                case 134: t.bid_size = parse_double(val, vlen); break;
                case 135: t.ask_size = parse_double(val, vlen); break;
                case 52:
                case 60: t.exchange_ts_ns = parse_fix_timestamp(val, vlen); break;
                // --- hftfeed Top-of-Book repeating group (35=W, 268 entries) ---
                case 268: break; // NoMDEntries — group count, entries follow
                case 279: // MDUpdateAction for the next entries
                    flush_entry();
                    md_action = static_cast<int>(parse_double(val, vlen));
                    break;
                case 269: // new entry boundary
                    flush_entry();
                    md_type   = static_cast<int>(parse_double(val, vlen));
                    cur_px    = 0;
                    cur_size  = 0.0;
                    cur_open  = true;
                    break;
                case 270: // MDEntryPx — EXACT decimal -> Px, no strtod
                    cur_px = parse_px(val, vlen);
                    if (md_type == 0) {
                        t.bid = parse_px(val, vlen);
                        has_bid = true;
                    } else if (md_type == 1) {
                        t.ask = parse_px(val, vlen);
                        has_ask = true;
                    }
                    break;
                case 271: // MDEntrySize
                    cur_size = parse_double(val, vlen);
                    if (md_type == 0) t.bid_size = cur_size;
                    else if (md_type == 1) t.ask_size = cur_size;
                    break;
                case 272: { // MDEntryDate
                    const std::size_t n =
                        vlen < sizeof(md_date) - 1 ? vlen : sizeof(md_date) - 1;
                    std::memcpy(md_date, val, n);
                    md_date[n] = '\0';
                    break;
                }
                case 273: t.exchange_ts_ns = parse_fix_date_time(md_date, val, vlen); break;
                default: break; // 8/9/10/262 etc. ignored
            }
        }

        if (!soh) break;
        p = soh + 1;
    }

    flush_entry();
    if (r.depth_count == 0) { // legacy flat quotes: synthesize L1 book deltas
        if (has_bid) {
            DepthUpdate u{};
            u.side = Side::Buy;
            u.action = MdUpdateAction::New;
            u.price = t.bid;
            u.size  = t.bid_size > 0.0 ? t.bid_size : 1.0;
            r.depth[r.depth_count++] = u;
        }
        if (has_ask) {
            DepthUpdate u{};
            u.side = Side::Sell;
            u.action = MdUpdateAction::New;
            u.price = t.ask;
            u.size  = t.ask_size > 0.0 ? t.ask_size : 1.0;
            r.depth[r.depth_count++] = u;
        }
    }
    r.ok = has_symbol && (has_bid || has_ask);
    return r;
}

} // namespace hft
