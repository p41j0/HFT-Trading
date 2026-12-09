#pragma once
// Metrics: Prometheus-exposable runtime state.
//
// The trading loop publishes counter/gauge updates (relaxed atomics —
// monitoring values are approximate by design; no locks on the hot path).
// A background MetricsServer thread serves GET /metrics in the Prometheus
// text exposition format over plain HTTP (single-threaded accept loop,
// one scrape handled at a time — pull model, scrape every 15s is fine).
//
// Per-symbol slots: MAX_SYMBOLS slots whose NAMES are set once at startup
// (no strings mutate at runtime) plus atomic value arrays indexed by slot.
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace hft {

constexpr std::size_t kMaxMetricSymbols = 32;

struct MetricsSnap {
    // global counters
    std::atomic<std::uint64_t> ticks_popped{0};
    std::atomic<std::uint64_t> ticks_pushed{0};
    std::atomic<std::uint64_t> orders_sent{0};
    std::atomic<std::uint64_t> closes{0};
    std::atomic<std::uint64_t> fills{0};
    std::atomic<std::uint64_t> rejects{0};
    std::atomic<std::uint64_t> unmatched{0};
    std::atomic<std::uint64_t> risk_accepted{0};
    std::atomic<std::uint64_t> risk_rejected{0};
    std::atomic<std::uint64_t> stale_gated{0};
    // S2 Provider Registry: registered handles, fully quoted live handles and
    // the fail-closed Start gate (BACKTEST providers never count).
    std::atomic<int>           provider_total{0};
    std::atomic<int>           provider_quoted{0};
    std::atomic<int>           provider_ready{0};
    std::atomic<std::int64_t>  latency_sum_ns{0};
    std::atomic<std::uint64_t> latency_n{0};
    std::atomic<std::int64_t>  latency_max_ns{0};

    // ML Online Learning metrics
    std::atomic<std::uint64_t> ml_online_updates_total{0};      // total online weight updates
    std::atomic<std::uint64_t> ml_auto_promotions_total{0};     // total A/B promotions
    std::atomic<std::uint64_t> ml_checkpoint_saves_total{0};    // total model checkpoints
    // C: cross-venue ML gate decisions (observability, not trading).
    std::atomic<std::uint64_t> ml_gate_allows_total{0};
    std::atomic<std::uint64_t> ml_gate_vetoes_total{0};

    // Execution quality / risk analytics (roadmap #14)
    std::atomic<std::int64_t>  slip_sum_points{0};   // adverse slippage sum (points)
    std::atomic<std::uint64_t> slip_n{0};            // fills measured
    std::atomic<std::int64_t>  unrealized_cents{0};  // mark-to-market P&L x100
    std::atomic<std::int64_t>  var99_cents{0};       // historical VaR 99 x100
    // R-15 clock discipline: median exchange-vs-local offset, breach flag.
    std::atomic<std::int64_t>  clock_offset_us{0};
    std::atomic<int>           clock_breached{0};
    // R-08 FIX market-data sequence gaps / depth rebuilds.
    std::atomic<std::uint64_t> fix_gaps{0};
    std::atomic<std::uint64_t> fix_gap_resyncs{0};
    // R-02 follower positions outside the fan-out ticket map.
    std::atomic<std::uint64_t> fanout_orphans{0};

    // Phase 0 protective guards (own-trades mode). Trips latch until restart;
    // blocked is a 0/1 gauge for Prometheus panels and alerting.
    std::atomic<std::uint64_t> exec_guard_trips{0};
    std::atomic<std::uint64_t> slip_guard_trips{0};
    std::atomic<int>           exec_guard_blocked{0};
    std::atomic<int>           slip_guard_blocked{0};
    // S7 Session Control: equity-in-points trailing drawdown gate.
    std::atomic<std::uint64_t> session_dd_trips{0};
    std::atomic<int>           session_dd_blocked{0};
    // S5 Execution Control external-provider probe.
    std::atomic<std::uint64_t> exec_probe_runs{0};
    std::atomic<std::uint64_t> exec_probe_slow{0};
    std::atomic<std::uint64_t> exec_probe_failures{0};
    std::atomic<int>           exec_probe_blocked{0};
    std::atomic<int>           exec_probe_ready{0};
    std::atomic<std::int64_t>  exec_probe_open_us{0};
    std::atomic<std::int64_t>  exec_probe_close_us{0};

    // per-symbol gauges (slot index = engine index)
    std::atomic<std::uint64_t> sym_orders[kMaxMetricSymbols];
    std::atomic<std::uint64_t> sym_fills[kMaxMetricSymbols];
    std::atomic<std::uint64_t> sym_rejects[kMaxMetricSymbols];
    std::atomic<std::uint64_t> sym_closes[kMaxMetricSymbols];
    std::atomic<std::int64_t>  sym_net_lots[kMaxMetricSymbols];        // micro-lots
    std::atomic<std::int64_t>  sym_realized_cents[kMaxMetricSymbols]; // dollars x100
    std::atomic<int>           sym_active[kMaxMetricSymbols];

    MetricsSnap() {
        for (std::size_t i = 0; i < kMaxMetricSymbols; ++i) {
            sym_orders[i].store(0, std::memory_order_relaxed);
            sym_fills[i].store(0, std::memory_order_relaxed);
            sym_rejects[i].store(0, std::memory_order_relaxed);
            sym_closes[i].store(0, std::memory_order_relaxed);
            sym_net_lots[i].store(0, std::memory_order_relaxed);
            sym_realized_cents[i].store(0, std::memory_order_relaxed);
            sym_active[i].store(0, std::memory_order_relaxed);
        }
        ml_online_updates_total.store(0, std::memory_order_relaxed);
        ml_auto_promotions_total.store(0, std::memory_order_relaxed);
        ml_gate_allows_total.store(0, std::memory_order_relaxed);
        ml_gate_vetoes_total.store(0, std::memory_order_relaxed);
        ml_checkpoint_saves_total.store(0, std::memory_order_relaxed);
        slip_sum_points.store(0, std::memory_order_relaxed);
        slip_n.store(0, std::memory_order_relaxed);
        unrealized_cents.store(0, std::memory_order_relaxed);
        var99_cents.store(0, std::memory_order_relaxed);
    }
};

class MetricsServer {
public:
    // binds host:port and starts the scrape thread; metrics_snap and the
    // symbol-name list must outlive the server.
    MetricsServer(MetricsSnap& snap, const std::string& host,
                  std::uint16_t port, const std::string* symbol_names,
                  std::size_t symbol_count,
                  const std::string& bearer_token = "");
    ~MetricsServer();

    // Prometheus text exposition body (public for unit tests).
    std::string build_metrics_body() const;

private:
    void serve_loop();
    MetricsSnap& snap_;
    std::string  host_;
    std::uint16_t port_;
    std::string  token_;
    std::string  symbols_[kMaxMetricSymbols];
    std::size_t  symbol_count_ = 0;
    std::thread  thread_;
    std::atomic<bool> stop_{false};
};

} // namespace hft
