#pragma once
// Compliance toolkit (roadmap #16): tamper-evident order/report audit trail
// with a SHA-256 hash chain, market-surveillance heuristics and a clock
// discipline guard.
//
// ComplianceLog format: CSV, one event per line, header on first write.
// Columns: ts_ns,kind,order_id,engine,symbol,side,qty_micro,price_px,venue,
//          status,ticket,latency_ns,prev_hash,hash
// hash = SHA256(prev_hash || canonical(fields)). The first prev_hash is
// "GENESIS". verify() re-walks the file and reports the first break.
//
// Surveillance rules (heuristics, not regulatory certification):
//   - self-cross candidate: opposite-side order for the same symbol+venue
//     inside self_cross_ms
//   - reject-rate spike over the last N reports
//   - order-to-trade ratio over the last N reports
//
// ClockGuard tracks exchange-vs-local offsets (median) and flags drift.
#include "types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace hft {

std::string sha256_hex(const std::string& data);

struct ComplianceEvent {
    Nanos         ts_ns = 0;
    std::uint32_t kind = 0; // 1=order, 2=report, 3=control, 4=alert
    std::uint64_t order_id = 0;
    std::string   engine;
    std::string   symbol;
    Side          side = Side::Buy;
    Lots          qty = 0;
    Px            price = 0;
    std::uint32_t venue = 0;
    std::string   status;
    std::uint64_t ticket = 0;
    Nanos         latency_ns = 0;
};

class ComplianceLog {
public:
    explicit ComplianceLog(std::string path);
    bool enabled() const noexcept { return !path_.empty(); }
    const std::string& path() const noexcept { return path_; }

    bool append(const ComplianceEvent& ev);
    std::size_t lines() const;
    bool verify(std::string* err = nullptr) const;

    // Retention: delete files in the log's directory older than `days`.
    void prune_older_than(int days) const;

private:
    std::string path_;
    std::string prev_hash_ = "GENESIS";
};

class Surveillance {
public:
    struct Config {
        int    self_cross_ms = 250;
        double reject_rate = 0.5;   // alert above this (0..1)
        double otr_max = 10.0;      // orders per trade
        std::size_t window = 50;
    };
    explicit Surveillance(Config cfg) : cfg_(cfg) {}

    // Returns an alert message ("" = none).
    std::string on_order(Nanos ts, const std::string& symbol, Side side,
                         std::uint32_t venue);
    std::string on_report(Nanos ts, const std::string& status);

    double reject_rate() const;
    double order_trade_ratio() const;
    std::uint64_t orders() const noexcept { return orders_; }
    std::uint64_t trades() const noexcept { return trades_; }

private:
    struct OpenOrder {
        Nanos ts;
        std::string symbol;
        Side side;
        std::uint32_t venue;
    };
    Config cfg_;
    std::deque<OpenOrder> recent_;
    std::deque<int> reports_; // 1=fill, 0=reject
    std::uint64_t orders_ = 0;
    std::uint64_t trades_ = 0;
    std::deque<Nanos> last_alert_;
};

class ClockGuard {
public:
    void sample(Nanos exchange_ns, Nanos recv_ns) {
        if (exchange_ns <= 0 || recv_ns <= 0) return;
        offsets_.push_back(static_cast<double>(recv_ns - exchange_ns) / 1e6);
        while (offsets_.size() > 256) offsets_.pop_front();
    }
    double median_offset_ms() const {
        if (offsets_.empty()) return 0.0;
        std::vector<double> v(offsets_.begin(), offsets_.end());
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    }
    bool breached(double max_abs_ms) const {
        if (max_abs_ms <= 0.0 || offsets_.size() < 10) return false;
        return std::fabs(median_offset_ms()) > max_abs_ms;
    }

private:
    std::deque<double> offsets_;
};

} // namespace hft