#include "hft/compliance.hpp"

#include <mbedtls/sha256.h>

#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace hft {

namespace {

std::string hex(const unsigned char* d, std::size_t n) {
    static const char* t = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        s += t[d[i] >> 4];
        s += t[d[i] & 0xF];
    }
    return s;
}

std::string canonical(const ComplianceEvent& e) {
    std::ostringstream o;
    o << e.ts_ns << ',' << e.kind << ',' << e.order_id << ',' << e.engine
      << ',' << e.symbol << ',' << (e.side == Side::Buy ? 'B' : 'S') << ','
      << e.qty << ',' << e.price << ',' << e.venue << ',' << e.status << ','
      << e.ticket << ',' << e.latency_ns;
    return o.str();
}

std::string last_hash_of(const std::string& path) {
    std::ifstream f(path);
    if (!f) return "GENESIS";
    std::string line, last;
    while (std::getline(f, line)) {
        if (!line.empty()) last = line;
    }
    if (last.empty()) return "GENESIS";
    const std::size_t comma = last.rfind(',');
    if (comma == std::string::npos) return "GENESIS";
    const std::string h = last.substr(comma + 1);
    return h.size() == 64 ? h : "GENESIS";
}

} // namespace

std::string sha256_hex(const std::string& data) {
    unsigned char digest[32] = {};
    mbedtls_sha256(reinterpret_cast<const unsigned char*>(data.data()),
                   data.size(), digest, 0);
    return hex(digest, sizeof(digest));
}

ComplianceLog::ComplianceLog(std::string path) : path_(std::move(path)) {
    if (path_.empty()) return;
    prev_hash_ = last_hash_of(path_);
    // Anchor checkpoints carry the running event number over the file's
    // whole lifetime (not this process), so resume the index on restart.
    events_ = lines();
}

bool ComplianceLog::append(const ComplianceEvent& ev) {
    if (path_.empty()) return false;
    std::error_code ec;
    const auto parent = std::filesystem::path(path_).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    const bool fresh = !std::filesystem::exists(path_);
    std::ofstream f(path_, std::ios::app);
    if (!f) return false;
    if (fresh)
        f << "ts_ns,kind,order_id,engine,symbol,side,qty_micro,price_px,venue,"
             "status,ticket,latency_ns,prev_hash,hash\n";
    // CSV fields must stay comma-free (the hash is computed over the rows as
    // written, verify() re-parses the same fields)
    ComplianceEvent e2 = ev;
    for (auto* s : {&e2.engine, &e2.symbol, &e2.status})
        std::replace(s->begin(), s->end(), ',', ';');
    const std::string row = canonical(e2);
    const std::string h = sha256_hex(prev_hash_ + "|" + row);
    f << row << ',' << prev_hash_ << ',' << h << '\n';
    f.flush();
    if (!f) return false;
    prev_hash_ = h;
    ++events_;
    if (anchor_ != nullptr && anchor_every_ > 0 &&
        events_ % anchor_every_ == 0)
        anchor_->append(events_, h, e2.ts_ns, nullptr); // best effort
    return true;
}

std::size_t ComplianceLog::lines() const {
    std::ifstream f(path_);
    if (!f) return 0;
    std::size_t n = 0;
    std::string l;
    while (std::getline(f, l)) {
        if (!l.empty() && l.rfind("ts_ns,", 0) != 0) ++n;
    }
    return n;
}

bool ComplianceLog::verify(std::string* err) const {
    std::ifstream f(path_);
    if (!f) {
        if (err) *err = "log not found";
        return false;
    }
    std::string prev = "GENESIS";
    std::string line;
    std::size_t n = 0;
    while (std::getline(f, line)) {
        if (line.empty() || line.rfind("ts_ns,", 0) == 0) continue;
        // row(12 fields) , prev , hash
        std::vector<std::string> fld;
        std::size_t start = 0;
        while (true) {
            const std::size_t c = line.find(',', start);
            if (c == std::string::npos) {
                fld.push_back(line.substr(start));
                break;
            }
            fld.push_back(line.substr(start, c - start));
            start = c + 1;
        }
        if (fld.size() != 14) {
            if (err) *err = "malformed line " + std::to_string(n + 1);
            return false;
        }
        std::string row;
        for (std::size_t i = 0; i < 12; ++i) {
            if (i) row += ',';
            row += fld[i];
        }
        if (fld[12] != prev) {
            if (err) *err = "prev_hash break at line " + std::to_string(n + 1);
            return false;
        }
        const std::string h = sha256_hex(prev + "|" + row);
        if (h != fld[13]) {
            if (err) *err = "hash mismatch at line " + std::to_string(n + 1);
            return false;
        }
        prev = h;
        ++n;
    }
    return true;
}

void ComplianceLog::prune_older_than(int days) const {
    if (days <= 0) return;
    const auto dir = std::filesystem::path(path_).parent_path();
    if (dir.empty()) return;
    const auto cutoff = std::filesystem::file_time_type::clock::now() -
                        std::chrono::hours(24 * days);
    std::error_code ec;
    for (auto& p : std::filesystem::directory_iterator(dir, ec)) {
        if (!p.is_regular_file(ec)) continue;
        const auto wt = std::filesystem::last_write_time(p.path(), ec);
        if (!ec && wt < cutoff) std::filesystem::remove(p.path(), ec);
    }
}

std::string Surveillance::on_order(Nanos ts, const std::string& symbol,
                                   Side side, std::uint32_t venue) {
    const Nanos win = static_cast<Nanos>(cfg_.self_cross_ms) * 1000000LL;
    for (const auto& o : recent_) {
        if (ts - o.ts > win) break;
        if (o.symbol == symbol && o.venue == venue && o.side != side)
            return "self-cross candidate " + symbol;
    }
    recent_.push_back({ts, symbol, side, venue});
    while (recent_.size() > cfg_.window) recent_.pop_front();
    ++orders_;
    if (trades_ > 0 && last_alert_.empty()) {
        const double otr = static_cast<double>(orders_) /
                           static_cast<double>(trades_);
        if (otr > cfg_.otr_max) {
            last_alert_.push_back(ts);
            return "order-to-trade ratio " + std::to_string(otr);
        }
    }
    return {};
}

std::string Surveillance::on_report(Nanos /*ts*/, const std::string& status) {
    const bool fill = status.rfind("FILLED", 0) == 0;
    reports_.push_back(fill ? 1 : 0);
    while (reports_.size() > cfg_.window) reports_.pop_front();
    if (fill) {
        ++trades_;
    } else if (status.rfind("REJECTED", 0) == 0) {
        if (reports_.size() >= 10 && reject_rate() > cfg_.reject_rate &&
            last_alert_.empty()) {
            last_alert_.push_back(now_ns());
            return "reject-rate spike " + std::to_string(reject_rate());
        }
    }
    return {};
}

double Surveillance::reject_rate() const {
    if (reports_.empty()) return 0.0;
    std::size_t rej = 0;
    for (int r : reports_) rej += (r == 0 ? 1 : 0);
    return static_cast<double>(rej) / static_cast<double>(reports_.size());
}

double Surveillance::order_trade_ratio() const {
    if (trades_ == 0) return static_cast<double>(orders_);
    return static_cast<double>(orders_) / static_cast<double>(trades_);
}

} // namespace hft