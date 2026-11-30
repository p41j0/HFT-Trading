#pragma once
// WP7 S20 telemetry, provider side.
//
// When trace_enabled is on, every engine session writes:
//   <dir>/settings_<session>.xml      safe settings snapshot (no secrets)
//   <dir>/<provider>.ticks            binary per-provider tick trace
//   <dir>/qu_<provider>.csv          optional per-update quote CSV
//   <dir>/db_<engine>.csv            optional order lifecycle CSV
//   <dir>/summary_trades.csv         Trades Discovery per engine
//   <dir>/summary_feed.csv           Feed Speed Compare per provider pair
//   <dir>/summary.txt                human/status-bar view
//
// Trade discovery:
//   order duration      send -> first FILLED report (ms)
//   fast fill ratio     fills faster than 1 s
//   hold time           entry fill -> closing FILLED report
//   win rate < 1 s      winning trades closed within 1 s
//   toxic %             share of ALL closed trades that were fast (< 1 s)
//                       losers
//   fast-loss %         share of the under-1 s closed trades that lost; this
//                       is the toxic-fill signal (0 when no fast close)
//
// Feed speed compare uses the SAME host receive clock for both providers.
// delta = t(a) - t(b) on paired updates within trace_feed_window_ms; a_lead
// means a's update arrived first (delta < 0). Exchange clocks are not used
// for the comparison, so clock skew between brokers cannot flip the result.
#include "execution.hpp"
#include "tick_writer.hpp"
#include "types.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace hft {

class TraceRecorder {
public:
    TraceRecorder() = default;
    TraceRecorder(std::string dir, std::map<std::uint32_t, std::string> labels,
                  bool quotes_csv = false, Nanos feed_window_ns = 250000000LL)
        : dir_(std::move(dir)), labels_(std::move(labels)),
          quotes_csv_(quotes_csv), feed_window_ns_(feed_window_ns) {
        if (dir_.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(dir_, ec);
        ok_ = !ec && std::filesystem::is_directory(dir_);
        if (ok_) {
            session_ = std::to_string(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
            std::printf("TRACE recorder: %s\n", dir_.c_str());
        } else {
            std::printf("TRACE recorder: cannot create %s\n", dir_.c_str());
        }
    }
    ~TraceRecorder() {
        if (!ok_) return;
        flush_summary();
        for (auto& [k, f] : tick_files_) if (f != nullptr) std::fclose(f);
        for (auto& [k, f] : qu_files_) if (f != nullptr) std::fclose(f);
        for (auto& [k, f] : db_files_) if (f != nullptr) std::fclose(f);
    }
    TraceRecorder(const TraceRecorder&) = delete;
    TraceRecorder& operator=(const TraceRecorder&) = delete;

    bool ok() const noexcept { return ok_; }
    const std::string& dir() const noexcept { return dir_; }
    const std::string& session() const noexcept { return session_; }
    bool quotes_csv() const noexcept { return quotes_csv_; }

    void write_settings(const std::string& engine,
                        const std::vector<std::pair<std::string, std::string>>& kv) {
        if (!ok_) return;
        const std::string path = dir_ + "/settings_" + session_ + ".xml";
        std::FILE* f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) return;
        std::fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
        std::fprintf(f, "<hft_trace engine=\"%s\" session=\"%s\">\n",
                     xml_escape(engine).c_str(), session_.c_str());
        std::fprintf(f, "  <providers>\n");
        for (const auto& [vid, name] : labels_)
            std::fprintf(f, "    <provider id=\"%u\" name=\"%s\"/>\n",
                         static_cast<unsigned>(vid),
                         xml_escape(name).c_str());
        std::fprintf(f, "  </providers>\n");
        std::fprintf(f, "  <settings>\n");
        for (const auto& [key, value] : kv)
            std::fprintf(f, "    <%s>%s</%s>\n", key.c_str(),
                         xml_escape(value).c_str(), key.c_str());
        std::fprintf(f, "  </settings>\n");
        std::fprintf(f, "</hft_trace>\n");
        std::fclose(f);
    }

    void on_tick(const TickData& t) {
        if (!ok_) return;
        const std::string& provider = label(t.venue_id);

        if (std::FILE* f = tick_file(t.venue_id, provider)) {
            TickRecord rec{};
            rec.receive_ns  = t.receive_ts_ns;
            rec.exchange_ns = t.exchange_ts_ns;
            rec.venue_id    = t.venue_id;
            std::strncpy(rec.symbol, t.symbol, sizeof(rec.symbol) - 1);
            rec.bid = t.bid;
            rec.ask = t.ask;
            rec.bid_size = t.bid_size;
            rec.ask_size = t.ask_size;
            std::fwrite(&rec, sizeof(rec), 1, f);
            if (++tick_writes_ % 1024 == 0) std::fflush(f);
        }
        if (quotes_csv_) {
            if (std::FILE* f = qu_file(provider)) {
                std::fprintf(f, "%llu,%llu,%llu,%llu,%llu,%.4f,%.4f\n",
                             static_cast<unsigned long long>(t.receive_ts_ns),
                             static_cast<unsigned long long>(t.exchange_ts_ns),
                             static_cast<unsigned long long>(t.venue_id),
                             static_cast<unsigned long long>(t.bid),
                             static_cast<unsigned long long>(t.ask),
                             t.bid_size, t.ask_size);
            }
        }

        // Feed Speed Compare: compare arrival of this update with the last
        // update of every other provider on the same symbol.
        for (const auto& [vid, prev] : last_tick_) {
            if (vid == t.venue_id) continue;
            if (std::strncmp(prev.symbol, t.symbol, sizeof(t.symbol)) != 0)
                continue;
            const std::uint64_t a = std::min<std::uint32_t>(vid, t.venue_id);
            const std::uint64_t b = std::max<std::uint32_t>(vid, t.venue_id);
            const std::int64_t t_a = vid == a
                                         ? prev.receive_ts_ns
                                         : t.receive_ts_ns;
            const std::int64_t t_b = vid == b
                                         ? prev.receive_ts_ns
                                         : t.receive_ts_ns;
            const std::int64_t delta = t_a - t_b;
            if (delta > feed_window_ns_ || delta < -feed_window_ns_)
                continue;
            FeedStat& fs = feed_[key_of(a, b)];
            fs.a = a;
            fs.b = b;
            ++fs.samples;
            fs.sum_delta += delta;
            fs.last_delta = delta;
            if (delta < 0) ++fs.a_lead;
            else if (delta > 0) ++fs.b_lead;
        }
        last_tick_[t.venue_id] = t;
    }

    void on_order(std::uint64_t id, const std::string& engine,
                  const OrderRequest& o, Nanos now) {
        if (!ok_) return;
        SentOrder s{};
        s.engine = engine;
        s.venue = o.venue_id;
        s.side = o.side;
        s.lots = o.qty;
        s.ref = o.limit_price;
        s.sent_ns = now;
        s.is_exit = o.position_id != 0;
        std::strncpy(s.symbol, o.symbol, sizeof(s.symbol) - 1);
        sent_[id] = std::move(s);
        if (sent_.size() > 8192) {
            auto oldest = sent_.begin();
            for (auto it = sent_.begin(); it != sent_.end(); ++it)
                if (it->second.sent_ns < oldest->second.sent_ns) oldest = it;
            sent_.erase(oldest);
        }
        EngineStat& st = engines_[engine];
        ++st.orders;
        if (std::FILE* f = db_file(engine)) {
            std::fprintf(f, "%llu,SEND,%llu,0,%u,%s,%s,%lld,%lld,%s,%llu\n",
                         static_cast<unsigned long long>(now),
                         static_cast<unsigned long long>(id),
                         static_cast<unsigned>(o.venue_id), o.symbol,
                         o.side == Side::Buy ? "BUY" : "SELL",
                         static_cast<long long>(o.qty),
                         static_cast<long long>(o.limit_price),
                         o.position_id != 0 ? "close" : "entry",
                         static_cast<unsigned long long>(o.created_ns));
        }
    }

    void on_report(const ExecutionReport& r, const std::string& engine) {
        if (!ok_) return;
        auto sit = sent_.find(r.client_order_id);
        const std::string en = sit != sent_.end() ? sit->second.engine : engine;
        EngineStat& st = engines_[en];

        if (sit == sent_.end()) return;
        SentOrder& so = sit->second;
        if (std::FILE* f = db_file(en)) {
            std::fprintf(f, "%llu,REPORT,%llu,%llu,%u,%s,%s,%lld,%lld,%s,%llu\n",
                         static_cast<unsigned long long>(now_ns()),
                         static_cast<unsigned long long>(r.client_order_id),
                         static_cast<unsigned long long>(r.position_id),
                         static_cast<unsigned>(so.venue), so.symbol,
                         so.side == Side::Buy ? "BUY" : "SELL",
                         static_cast<long long>(so.lots),
                         static_cast<long long>(r.avg_price), r.status,
                         static_cast<unsigned long long>(r.latency_ns));
        }
        const bool terminal =
            std::strcmp(r.status, "FILLED") == 0 ||
            std::strcmp(r.status, "REJECTED") == 0;

        if (std::strstr(r.status, "REJECTED") != nullptr) {
            ++st.rejects;
        } else if (std::strstr(r.status, "FILL") != nullptr) {
            if (!so.is_exit) {
                if (!so.fill_counted) {
                    so.fill_counted = true;
                    ++st.fills;
                    const auto lat = r.done_ns > 0
                                         ? r.done_ns - so.sent_ns
                                         : now_ns() - so.sent_ns;
                    if (lat > 0) {
                        st.fill_ms_sum += lat / 1000000LL;
                        ++st.fill_ms_n;
                        if (lat <= 1000000000LL) ++st.fast_fills;
                    }
                }
                if (r.position_id != 0 && r.status[0] == 'F') {
                    OpenFill& of = open_[r.position_id];
                    of.engine = so.engine;
                    of.venue = so.venue;
                    of.side = so.side;
                    of.lots = r.filled_qty > 0 ? r.filled_qty : so.lots;
                    of.px = r.avg_price;
                    of.ts_ns = r.done_ns > 0 ? r.done_ns : now_ns();
                    std::strncpy(of.symbol, so.symbol, sizeof(of.symbol) - 1);
                }
            } else if (r.position_id != 0 &&
                       std::strcmp(r.status, "FILLED") == 0) {
                const auto oit = open_.find(r.position_id);
                if (oit != open_.end()) {
                    const OpenFill& of = oit->second;
                    const Lots qty = of.lots > 0 ? of.lots : so.lots;
                    const bool long_side = of.side == Side::Buy;
                    const double pnl = static_cast<double>(
                                           (long_side ? r.avg_price - of.px
                                                      : of.px - r.avg_price)) *
                                       static_cast<double>(qty);
                    const Nanos hold = (r.done_ns > 0 ? r.done_ns : now_ns()) -
                                       of.ts_ns;
                    ++st.closed;
                    st.hold_ms_sum += hold / 1000000LL;
                    ++st.hold_ms_n;
                    if (pnl > 0.0) ++st.wins;
                    const bool fast = hold > 0 && hold <= 1000000000LL;
                    if (fast) {
                        ++st.fast_closed;
                        if (pnl > 0.0) ++st.win_fast;
                        else if (pnl < 0.0) ++st.toxic;
                    }
                    open_.erase(oit);
                }
            }
        }
        if (terminal) sent_.erase(sit);
    }

    void flush_summary() {
        if (!ok_) return;
        write_trade_summary();
        write_feed_summary();
    }

private:
    struct SentOrder {
        std::string engine;
        std::uint32_t venue = 0;
        Side side = Side::Buy;
        Lots lots = 0;
        Px ref = 0;
        Nanos sent_ns = 0;
        bool is_exit = false;
        bool fill_counted = false;
        char symbol[12] = {};
    };
    struct OpenFill {
        std::string engine;
        std::uint32_t venue = 0;
        Side side = Side::Buy;
        Lots lots = 0;
        Px px = 0;
        Nanos ts_ns = 0;
        char symbol[12] = {};
    };
    struct EngineStat {
        std::uint64_t orders = 0, fills = 0, rejects = 0, fast_fills = 0;
        std::uint64_t closed = 0, wins = 0, fast_closed = 0, win_fast = 0;
        std::uint64_t toxic = 0;
        std::uint64_t fill_ms_sum = 0, fill_ms_n = 0;
        std::uint64_t hold_ms_sum = 0, hold_ms_n = 0;
    };
    struct FeedStat {
        std::uint32_t a = 0, b = 0;
        std::uint64_t samples = 0, a_lead = 0, b_lead = 0;
        std::int64_t sum_delta = 0, last_delta = 0;
    };

    static std::string xml_escape(const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (const char c : s) {
            switch (c) {
                case '&': out += "&amp;"; break;
                case '<': out += "&lt;"; break;
                case '>': out += "&gt;"; break;
                case '"': out += "&quot;"; break;
                case '\'': out += "&apos;"; break;
                default: out.push_back(c); break;
            }
        }
        return out;
    }
    static std::string safe_name(const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (const char c : s) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                            c == '.';
            out.push_back(ok ? c : '_');
        }
        if (out.empty()) out = "unknown";
        return out;
    }
    const std::string& label(std::uint32_t venue) {
        const auto it = labels_.find(venue);
        if (it != labels_.end()) return it->second;
        const std::string key = "V" + std::to_string(venue);
        return labels_.emplace(venue, key).first->second;
    }
    static std::string key_of(std::uint32_t a, std::uint32_t b) {
        return std::to_string(a) + ":" + std::to_string(b);
    }
    static std::FILE* open_append(const std::string& path) {
        std::FILE* f = std::fopen(path.c_str(), "wb");
        if (f != nullptr) std::setvbuf(f, nullptr, _IOFBF, 1 << 20);
        return f;
    }
    std::FILE* tick_file(std::uint32_t venue, const std::string& label) {
        auto it = tick_files_.find(venue);
        if (it != tick_files_.end()) return it->second;
        const std::string path = dir_ + "/" + safe_name(label) + ".ticks";
        std::FILE* f = open_append(path);
        if (f != nullptr) {
            const char magic[8] = {'H', 'F', 'T', 'T', 'I', 'C', 'K', '1'};
            const std::uint32_t ver = 1;
            std::fwrite(magic, 1, sizeof(magic), f);
            std::fwrite(&ver, sizeof(ver), 1, f);
            std::fwrite(&venue, sizeof(venue), 1, f);
        }
        tick_files_[venue] = f;
        return f;
    }
    std::FILE* qu_file(const std::string& label) {
        auto it = qu_files_.find(label);
        if (it != qu_files_.end()) return it->second;
        const std::string path = dir_ + "/qu_" + safe_name(label) + ".csv";
        std::FILE* f = open_append(path);
        if (f != nullptr)
            std::fprintf(f, "recv_ns,exchange_ns,venue,bid_px,ask_px,bid_sz,ask_sz\n");
        qu_files_[label] = f;
        return f;
    }
    std::FILE* db_file(const std::string& engine) {
        auto it = db_files_.find(engine);
        if (it != db_files_.end()) return it->second;
        const std::string path = dir_ + "/db_" + safe_name(engine) + ".csv";
        std::FILE* f = open_append(path);
        if (f != nullptr)
            std::fprintf(f, "ts_ns,event,order_id,ticket,venue,symbol,side,lots,px,status,latency_ns\n");
        db_files_[engine] = f;
        return f;
    }

    void write_trade_summary() {
        const std::string path = dir_ + "/summary_trades.csv";
        std::FILE* f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) return;
        std::fprintf(f, "engine,orders,fills,rejects,avg_fill_ms,fast_fill_pct,"
                        "closed,win_pct,fast_closed,win_lt_1s_pct,fast_loss_pct,"
                        "toxic_pct,avg_hold_ms\n");
        for (const auto& [name, st] : engines_) {
            const double fill_ms = st.fill_ms_n != 0
                ? static_cast<double>(st.fill_ms_sum) /
                      static_cast<double>(st.fill_ms_n) : 0.0;
            const double fast_pct = st.fills != 0
                ? 100.0 * static_cast<double>(st.fast_fills) /
                      static_cast<double>(st.fills) : 0.0;
            const double win_pct = st.closed != 0
                ? 100.0 * static_cast<double>(st.wins) /
                      static_cast<double>(st.closed) : 0.0;
            const double fast_win_pct = st.fast_closed != 0
                ? 100.0 * static_cast<double>(st.win_fast) /
                      static_cast<double>(st.fast_closed) : 0.0;
            const double toxic_pct = st.closed != 0
                ? 100.0 * static_cast<double>(st.toxic) /
                      static_cast<double>(st.closed) : 0.0;
            const double fast_loss_pct = st.fast_closed != 0
                ? 100.0 * static_cast<double>(st.toxic) /
                      static_cast<double>(st.fast_closed) : 0.0;
            const double hold_ms = st.hold_ms_n != 0
                ? static_cast<double>(st.hold_ms_sum) /
                      static_cast<double>(st.hold_ms_n) : 0.0;
            std::fprintf(f,
                         "%s,%llu,%llu,%llu,%.3f,%.2f,%llu,%.2f,%llu,%.2f,"
                         "%.2f,%.2f,%.3f\n",
                         name.c_str(),
                         static_cast<unsigned long long>(st.orders),
                         static_cast<unsigned long long>(st.fills),
                         static_cast<unsigned long long>(st.rejects),
                         fill_ms, fast_pct,
                         static_cast<unsigned long long>(st.closed),
                         win_pct,
                         static_cast<unsigned long long>(st.fast_closed),
                         fast_win_pct, fast_loss_pct, toxic_pct, hold_ms);
        }
        std::fclose(f);

        const std::string txt = dir_ + "/summary.txt";
        std::FILE* t = std::fopen(txt.c_str(), "wb");
        if (t == nullptr) return;
        std::fprintf(t, "HFT trace summary session=%s\n", session_.c_str());
        for (const auto& [name, st] : engines_)
            std::fprintf(t,
                         "%-12s orders=%llu fills=%llu rejects=%llu "
                         "fast_fill=%llu closed=%llu wins=%llu toxic=%llu\n",
                         name.c_str(),
                         static_cast<unsigned long long>(st.orders),
                         static_cast<unsigned long long>(st.fills),
                         static_cast<unsigned long long>(st.rejects),
                         static_cast<unsigned long long>(st.fast_fills),
                         static_cast<unsigned long long>(st.closed),
                         static_cast<unsigned long long>(st.wins),
                         static_cast<unsigned long long>(st.toxic));
        std::fclose(t);
    }

    void write_feed_summary() {
        const std::string path = dir_ + "/summary_feed.csv";
        std::FILE* f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) return;
        std::fprintf(f, "provider_a,provider_b,samples,a_lead,b_lead,"
                        "avg_a_minus_b_us,last_a_minus_b_us\n");
        for (const auto& [key, fs] : feed_) {
            (void)key;
            const double avg_us = fs.samples != 0
                ? static_cast<double>(fs.sum_delta) /
                      static_cast<double>(fs.samples) / 1000.0
                : 0.0;
            std::fprintf(f, "%s,%s,%llu,%llu,%llu,%.1f,%.1f\n",
                         label(fs.a).c_str(), label(fs.b).c_str(),
                         static_cast<unsigned long long>(fs.samples),
                         static_cast<unsigned long long>(fs.a_lead),
                         static_cast<unsigned long long>(fs.b_lead),
                         avg_us,
                         static_cast<double>(fs.last_delta) / 1000.0);
        }
        std::fclose(f);
    }

    bool ok_ = false;
    std::string dir_;
    std::string session_;
    std::map<std::uint32_t, std::string> labels_;
    bool quotes_csv_ = false;
    Nanos feed_window_ns_ = 250000000LL;
    std::uint64_t tick_writes_ = 0;

    std::map<std::uint64_t, SentOrder> sent_;
    std::map<std::uint64_t, OpenFill> open_;
    std::map<std::string, EngineStat> engines_;
    std::map<std::string, FeedStat> feed_;
    std::map<std::uint32_t, TickData> last_tick_;
    std::map<std::uint32_t, std::FILE*> tick_files_;
    std::map<std::string, std::FILE*> qu_files_;
    std::map<std::string, std::FILE*> db_files_;
};

} // namespace hft
