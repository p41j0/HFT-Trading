#include "hft/execution.hpp"

#include <cstdio>
#include <utility>

namespace hft {

std::uint64_t MarketFokGateway::send_order(const OrderRequest& req) {
    const std::uint64_t id = req.client_order_id ? req.client_order_id : next_id_++;
    const Nanos         t0 = now_ns();

    // TODO(Phase-1): encode a real FIX 4.4 NewOrderSingle —
    //   35=D | 55=symbol | 54=side (1/2) | 38=qty | 40=1 (market) | 18=F (FOK)
    //   | 59=4 (FOK TIF) — over an OpenOnload-accelerated TCP session.
    // The stub synthesises an immediate fill so the pipeline runs offline.
    ExecutionReport rep{};
    rep.client_order_id = id;
    rep.filled_qty      = req.qty;
    rep.avg_price       = req.limit_price; // caller passes the reference quote
    rep.done_ns         = now_ns();
    rep.latency_ns      = rep.done_ns - t0;
    std::snprintf(rep.status, sizeof(rep.status), "FILLED");

    {
        const std::lock_guard<std::mutex> lock(mtx_);
        reports_.push_back(rep);
    }
    ++orders_sent_;
    return id;
}

std::optional<ExecutionReport> MarketFokGateway::poll_report() {
    const std::lock_guard<std::mutex> lock(mtx_);
    if (reports_.empty()) return std::nullopt;
    ExecutionReport rep = std::move(reports_.front());
    reports_.pop_front();
    return rep;
}

} // namespace hft
