#include "hft/metrics.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace hft {
namespace {

#ifdef _WIN32
struct WsaInit {
    WsaInit() { WSAStartup(MAKEWORD(2, 2), &data); }
    ~WsaInit() { WSACleanup(); }
    WSADATA data;
};
WsaInit& wsa() {
    static WsaInit init;
    return init;
}
#endif

constexpr int kScrapeTimeoutSec = 2;

// Handles one scrape: read the request line, answer /metrics (Prometheus)
// or "/" (human-readable HTML dashboard, auto-refresh 2s).
void handle_scrape(int client, const MetricsSnap& snap,
                   const std::string* names, std::size_t count,
                   const std::string& token) {
    char req[2048] = {};
    std::string path = "/metrics";
    {
        std::size_t got = 0;
        while (got < sizeof(req) - 1) {
            fd_set rset;
            FD_ZERO(&rset);
#ifdef _WIN32
            FD_SET(static_cast<SOCKET>(client), &rset);
#else
            FD_SET(client, &rset);
#endif
            timeval tv{kScrapeTimeoutSec, 0};
            if (select(0, &rset, nullptr, nullptr, &tv) <= 0) break;
            const int n = ::recv(client, req + got,
                                 static_cast<int>(sizeof(req) - 1 - got), 0);
            if (n <= 0) break;
            got += static_cast<std::size_t>(n);
            req[got] = '\0';
            if (std::memchr(req, '\n', got)) {
                // request line + headers seen
                char method[8] = {}, target[256] = "/";
                if (std::sscanf(req, "%7s %255s", method, target) == 2)
                    path = target;
                break; // request line seen
            }
        }
    }

    if (!token.empty()) {
        const std::string need = "Authorization: Bearer " + token;
        const std::string need_crlf = need + "\r\n";
        const std::string need_lf   = need + "\n";
        if (std::strstr(req, need_crlf.c_str()) == nullptr &&
            std::strstr(req, need_lf.c_str()) == nullptr) {
            const std::string deny = "HTTP/1.0 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            ::send(client, deny.data(), static_cast<int>(deny.size()), 0);
            return;
        }
    }

    const bool is_html = path == "/" || path == "/ui";

    std::string body;
    body.reserve(4096);
    const auto gauge = [&](const char* name, const char* help, double v) {
        char line[192];
        body += "# TYPE "; body += name; body += " gauge\n";
        body += "# HELP "; body += name; body += " "; body += help; body += "\n";
        std::snprintf(line, sizeof(line), "%s %g\n", name, v);
        body += line;
    };
    const auto gauge_labelled = [&](const char* name, const char* help,
                                    const char* symbol, std::int64_t v) {
        char line[256];
        body += "# TYPE "; body += name; body += " gauge\n";
        body += "# HELP "; body += name; body += " "; body += help; body += "\n";
        std::snprintf(line, sizeof(line), "%s{symbol=\"%s\"} %lld\n", name,
                      symbol, static_cast<long long>(v));
        body += line;
    };

    gauge("hft_ticks_popped_total", "ticks consumed by the trading loop",
          static_cast<double>(snap.ticks_popped.load(std::memory_order_relaxed)));
    gauge("hft_ticks_pushed_total", "ticks pushed into the ring buffer",
          static_cast<double>(snap.ticks_pushed.load(std::memory_order_relaxed)));
    gauge("hft_orders_total", "orders submitted",
          static_cast<double>(snap.orders_sent.load(std::memory_order_relaxed)));
    gauge("hft_fills_total", "execution reports applied",
          static_cast<double>(snap.fills.load(std::memory_order_relaxed)));
    gauge("hft_rejects_total", "orders rejected by the venue",
          static_cast<double>(snap.rejects.load(std::memory_order_relaxed)));
    gauge("hft_risk_rejected_total", "signals blocked by the risk manager",
          static_cast<double>(snap.risk_rejected.load(std::memory_order_relaxed)));
    gauge("hft_stale_gated_total", "entries gated on stale feeds",
          static_cast<double>(snap.stale_gated.load(std::memory_order_relaxed)));
    gauge("hft_unmatched_total", "fills without a registered order",
          static_cast<double>(snap.unmatched.load(std::memory_order_relaxed)));
    // S2 Provider Registry / Start gate.
    gauge("hft_provider_total", "registered market-data/execution providers",
          static_cast<double>(snap.provider_total.load(std::memory_order_relaxed)));
    gauge("hft_provider_quoted", "live providers with every served symbol quoted",
          static_cast<double>(snap.provider_quoted.load(std::memory_order_relaxed)));
    gauge("hft_provider_ready", "1 when every live provider has quoted (Start open)",
          static_cast<double>(snap.provider_ready.load(std::memory_order_relaxed)));

    // Risk analytics / execution quality (#14)
    {
        const std::uint64_t sn = snap.slip_n.load(std::memory_order_relaxed);
        const std::int64_t  ss = snap.slip_sum_points.load(std::memory_order_relaxed);
        gauge("hft_slippage_avg_points", "average adverse slippage (points)",
              sn ? static_cast<double>(ss) / static_cast<double>(sn) : 0.0);
        gauge("hft_slippage_fills_total", "fills measured for slippage",
              static_cast<double>(sn));
        gauge("hft_unrealized_pnl", "mark-to-market unrealized P&L (ccy)",
              static_cast<double>(snap.unrealized_cents.load(std::memory_order_relaxed)) / 100.0);
        gauge("hft_var99", "historical VaR 99% of trade returns (ccy)",
              static_cast<double>(snap.var99_cents.load(std::memory_order_relaxed)) / 100.0);
        gauge("hft_clock_offset_ms", "median exchange-vs-local clock offset (ms)",
              static_cast<double>(snap.clock_offset_us.load(std::memory_order_relaxed)) / 1000.0);
        gauge("hft_clock_breached", "1 when the clock offset limit is breached",
              static_cast<double>(snap.clock_breached.load(std::memory_order_relaxed)));
        gauge("hft_fix_gaps_total", "FIX market-data sequence gaps detected",
              static_cast<double>(snap.fix_gaps.load(std::memory_order_relaxed)));
        gauge("hft_fix_gap_resyncs_total", "FIX depth books rebuilt after gap timeout",
              static_cast<double>(snap.fix_gap_resyncs.load(std::memory_order_relaxed)));
        gauge("hft_fanout_orphans", "follower positions not owned by the fan-out map",
              static_cast<double>(snap.fanout_orphans.load(std::memory_order_relaxed)));
    }

    // ML Online Learning metrics
    gauge("hft_ml_online_updates_total", "total ML weight updates from PnL feedback",
          static_cast<double>(snap.ml_online_updates_total.load(std::memory_order_relaxed)));
    gauge("hft_ml_auto_promotions_total", "total A/B strategy promotions",
          static_cast<double>(snap.ml_auto_promotions_total.load(std::memory_order_relaxed)));
    gauge("hft_ml_checkpoint_saves_total", "total model checkpoint saves",
          static_cast<double>(snap.ml_checkpoint_saves_total.load(std::memory_order_relaxed)));
    gauge("hft_ml_gate_allows_total", "cross-venue ML gate allow decisions",
          static_cast<double>(snap.ml_gate_allows_total.load(std::memory_order_relaxed)));
    gauge("hft_ml_gate_vetoes_total", "cross-venue ML gate veto decisions",
          static_cast<double>(snap.ml_gate_vetoes_total.load(std::memory_order_relaxed)));

    const double lat_avg =
        snap.latency_n.load(std::memory_order_relaxed)
            ? static_cast<double>(snap.latency_sum_ns.load(std::memory_order_relaxed)) /
                  static_cast<double>(snap.latency_n.load(std::memory_order_relaxed)) / 1e6
            : 0.0;
    gauge("hft_feed_latency_ms_avg", "feed latency average (receive - exchange)",
          lat_avg);
    gauge("hft_feed_latency_ms_max", "feed latency max",
          static_cast<double>(snap.latency_max_ns.load(std::memory_order_relaxed)) / 1e6);

    // Phase 0 protective guards (own-trades mode).
    gauge("hft_exec_guard_trips_total",
          "entries paused by Execution Control (slow fills)",
          static_cast<double>(snap.exec_guard_trips.load(std::memory_order_relaxed)));
    gauge("hft_slip_guard_trips_total",
          "entries paused by Slippage Control (excess adverse slippage)",
          static_cast<double>(snap.slip_guard_trips.load(std::memory_order_relaxed)));
    gauge("hft_exec_guard_blocked", "Execution Control currently blocking entries (0/1)",
          static_cast<double>(snap.exec_guard_blocked.load(std::memory_order_relaxed)));
    gauge("hft_slip_guard_blocked", "Slippage Control currently blocking entries (0/1)",
          static_cast<double>(snap.slip_guard_blocked.load(std::memory_order_relaxed)));
    gauge("hft_session_dd_trips_total",
          "entries paused by Session Control (equity-points drawdown)",
          static_cast<double>(snap.session_dd_trips.load(std::memory_order_relaxed)));
    gauge("hft_session_dd_blocked",
          "Session Control drawdown gate blocking entries (0/1)",
          static_cast<double>(snap.session_dd_blocked.load(std::memory_order_relaxed)));
    gauge("hft_exec_probe_runs_total",
          "external-provider execution probes completed",
          static_cast<double>(snap.exec_probe_runs.load(std::memory_order_relaxed)));
    gauge("hft_exec_probe_slow_total",
          "external-provider probes above the execution threshold",
          static_cast<double>(snap.exec_probe_slow.load(std::memory_order_relaxed)));
    gauge("hft_exec_probe_failures_total",
          "external-provider probes rejected or unresolved",
          static_cast<double>(snap.exec_probe_failures.load(std::memory_order_relaxed)));
    gauge("hft_exec_probe_blocked",
          "external-provider Execution Control blocking entries (0/1)",
          static_cast<double>(snap.exec_probe_blocked.load(std::memory_order_relaxed)));
    gauge("hft_exec_probe_ready",
          "external-provider probe attached and proven (0/1)",
          static_cast<double>(snap.exec_probe_ready.load(std::memory_order_relaxed)));
    gauge("hft_exec_probe_open_ms",
          "last external-provider open execution time (ms)",
          static_cast<double>(snap.exec_probe_open_us.load(std::memory_order_relaxed)) / 1000.0);
    gauge("hft_exec_probe_close_ms",
          "last external-provider close execution time (ms)",
          static_cast<double>(snap.exec_probe_close_us.load(std::memory_order_relaxed)) / 1000.0);

    for (std::size_t i = 0; i < count && i < kMaxMetricSymbols; ++i) {
        if (snap.sym_active[i].load(std::memory_order_relaxed) == 0) continue;
        gauge_labelled("hft_orders_total", "orders submitted", names[i].c_str(),
                       static_cast<std::int64_t>(
                           snap.sym_orders[i].load(std::memory_order_relaxed)));
        gauge_labelled("hft_fills_total", "fills applied", names[i].c_str(),
                       static_cast<std::int64_t>(
                           snap.sym_fills[i].load(std::memory_order_relaxed)));
        gauge_labelled("hft_rejects_total", "orders rejected", names[i].c_str(),
                       static_cast<std::int64_t>(
                           snap.sym_rejects[i].load(std::memory_order_relaxed)));
        gauge_labelled("hft_closes_total", "exit orders sent", names[i].c_str(),
                       static_cast<std::int64_t>(
                           snap.sym_closes[i].load(std::memory_order_relaxed)));
        gauge_labelled("hft_pos_net_lots_micro", "net position in micro-lots",
                       names[i].c_str(),
                       snap.sym_net_lots[i].load(std::memory_order_relaxed));
        gauge_labelled("hft_realized_cents", "realized P&L in dollars x100",
                       names[i].c_str(),
                       snap.sym_realized_cents[i].load(std::memory_order_relaxed));
    }

    if (is_html) {
        // human-readable dashboard: wrap the exposition in an auto-refresh page
        std::string pre;
        for (const char c : body) c == '<' ? (pre += "&lt;") : (pre += c);
        body = "<html><head><meta http-equiv=\"refresh\" content=\"2\">"
               "<style>body{background:#10151d;color:#d8dee9;font-family:"
               "Consolas,monospace;font-size:13px;padding:16px;}"
               "h1{color:#8fb29a;font-size:18px;margin:0 0 10px;}"
               "pre{margin:0;}</style>"
               "<title>HFT Platform — Live</title></head>"
               "<body><h1>HFT Platform — Live Metrics (refresh 2s)</h1>"
               "<pre>" + pre + "</pre></body></html>";
    }

    const char* ctype =
        is_html ? "text/html; charset=utf-8" : "text/plain; charset=utf-8";
    char hdr[192];
    std::snprintf(hdr, sizeof(hdr),
                  "HTTP/1.0 200 OK\r\nContent-Type: %s\r\n"
                  "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                  ctype, body.size());
    ::send(client, hdr, static_cast<int>(std::strlen(hdr)), 0);
    ::send(client, body.data(), static_cast<int>(body.size()), 0);
}

} // namespace

MetricsServer::MetricsServer(MetricsSnap& snap, const std::string& host,
                             std::uint16_t port, const std::string* names,
                             std::size_t symbol_count,
                             const std::string& bearer_token)
    : snap_(snap), host_(host), port_(port), token_(bearer_token) {
#ifdef _WIN32
    wsa();
#endif
    for (std::size_t i = 0; i < symbol_count && i < kMaxMetricSymbols; ++i)
        symbols_[i] = names[i];
    symbol_count_ = std::min<std::size_t>(symbol_count, kMaxMetricSymbols);
    thread_ = std::thread([this] { serve_loop(); });
}

MetricsServer::~MetricsServer() {
    stop_.store(true, std::memory_order_relaxed);
    if (thread_.joinable()) thread_.join();
}

std::string MetricsServer::build_metrics_body() const {
    // Test helper: reuse the scrape renderer without a socket.
    std::string body;
    const MetricsSnap& s = snap_;
    const auto gauge = [&](const char* name, double v) {
        char line[160];
        body += "# TYPE "; body += name; body += " gauge\n";
        std::snprintf(line, sizeof(line), "%s %g\n", name, v);
        body += line;
    };
    gauge("hft_ticks_popped_total",
          static_cast<double>(s.ticks_popped.load(std::memory_order_relaxed)));
    gauge("hft_orders_total",
          static_cast<double>(s.orders_sent.load(std::memory_order_relaxed)));
    for (std::size_t i = 0; i < symbol_count_; ++i) {
        if (s.sym_active[i].load(std::memory_order_relaxed) == 0) continue;
        char line[256];
        body += "# TYPE hft_pos_net_lots_micro gauge\n";
        std::snprintf(line, sizeof(line),
                      "hft_pos_net_lots_micro{symbol=\"%s\"} %lld\n",
                      symbols_[i].c_str(),
                      static_cast<long long>(s.sym_net_lots[i].load(std::memory_order_relaxed)));
        body += line;
        body += "# TYPE hft_realized_cents gauge\n";
        std::snprintf(line, sizeof(line),
                      "hft_realized_cents{symbol=\"%s\"} %lld\n",
                      symbols_[i].c_str(),
                      static_cast<long long>(s.sym_realized_cents[i].load(std::memory_order_relaxed)));
        body += line;
    }
    return body;
}

void MetricsServer::serve_loop() {
#ifdef _WIN32
    SOCKET listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_fd == INVALID_SOCKET) return;
#else
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return;
#endif
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr =
        (host_ == "127.0.0.1") ? htonl(INADDR_LOOPBACK) : INADDR_ANY;
    addr.sin_port        = htons(port_);
    int reuse = 1;
#ifdef _WIN32
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(listen_fd, 4) == SOCKET_ERROR) {
        closesocket(listen_fd);
        return;
    }
#else
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        listen(listen_fd, 4) < 0) {
        ::close(listen_fd);
        return;
    }
#endif

    while (!stop_.load(std::memory_order_relaxed)) {
        fd_set rset;
        FD_ZERO(&rset);
        FD_SET(listen_fd, &rset);
        timeval tv{0, 500000}; // 500 ms accept poll
        if (select(0, &rset, nullptr, nullptr, &tv) <= 0) continue;
        sockaddr_in peer{};
#ifdef _WIN32
        int peer_len = sizeof(peer);
        SOCKET client = accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (client == INVALID_SOCKET) continue;
#else
        socklen_t peer_len = sizeof(peer);
        int client = static_cast<int>(accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len));
        if (client < 0) continue;
#endif
        handle_scrape(static_cast<int>(client), snap_, symbols_, symbol_count_, token_);
#ifdef _WIN32
        closesocket(client);
#else
        ::close(client);
#endif
    }
#ifdef _WIN32
    closesocket(listen_fd);
#else
    ::close(listen_fd);
#endif
}

} // namespace hft
