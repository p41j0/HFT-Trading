// hft_bench — microbenchmarks for the hot components (roadmap #22).
//
// Measures the CPU-side budgets that the roadmap KPI table tracks:
//   parse_px / parse_lots (wire -> fixed point)
//   FixCodec::extract_frames (frame reassembly)
//   MomentumArbitrageStrategy::on_tick (signal generation)
//   RiskManager::validate (risk check)
//   build_ea_command (order serialisation)
//   TickBuffer push/pop round trip
//
// Usage: hft_bench [iterations]   (default 200000)
// Output: one line per benchmark: name, ns/op, ops/s. Exit 0 always unless an
// input is invalid; the CI can parse the numbers and compare to budgets.
#include "hft/ea_executor.hpp"
#include "hft/fix_session.hpp"
#include "hft/market_data.hpp"
#include "hft/risk.hpp"
#include "hft/strategy.hpp"
#include "hft/types.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace hft;

namespace {

template <typename Fn>
void bench(const char* name, std::size_t iters, Fn&& fn) {
    // warm-up
    for (int i = 0; i < 1000; ++i) fn();
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iters; ++i) fn();
    const auto t1 = std::chrono::steady_clock::now();
    const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    const double per = ns / static_cast<double>(iters);
    std::printf("%-34s %10.2f ns/op  %12.0f ops/s\n", name, per, 1e9 / (per > 0 ? per : 1));
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::size_t iters = 200000;
    if (argc > 1) iters = static_cast<std::size_t>(std::strtoull(argv[1], nullptr, 10));
    if (iters == 0) iters = 1;

    bench("parse_px", iters, [] {
        volatile Px v = parse_px("1.08456", 7);
        (void)v;
    });
    bench("parse_lots", iters, [] {
        volatile Lots v = parse_lots_lenient("0.01");
        (void)v;
    });

    // FIX frame extraction: two frames back-to-back in one buffer.
    std::vector<std::string> frames;
    frames.push_back(FixCodec::encode_frame(
        "FIX.4.4", {"35=W", "34=2", "49=cServer", "56=demo", "55=1",
                    "269=0", "270=1.08456", "269=1", "270=1.08458"}));
    frames.push_back(FixCodec::encode_frame(
        "FIX.4.4", {"35=0", "34=3", "49=cServer", "56=demo"}));
    std::string stream;
    for (const auto& f : frames) stream += f;
    bench("FixCodec::extract_frames x2", iters, [&] {
        FixCodec codec;
        std::vector<std::string> out;
        volatile auto n = codec.extract_frames(stream.data(), stream.size(), out);
        (void)n;
    });

    // Strategy signal generation (fast leads the slow venue).
    MomentumArbitrageStrategy strat(1, 2, "EURUSD", 1000, 20, 50, 1);
    TickData tick{};
    tick.venue_id = 1;
    std::strncpy(tick.symbol, "EURUSD", sizeof(tick.symbol) - 1);
    tick.bid = 1084550000;
    tick.ask = 1084560000;
    bench("MomentumArbitrageStrategy::on_tick", iters, [&] {
        strat.on_tick(tick);
        auto s = strat.poll_signal();
        (void)s;
    });

    RiskManager risk(RiskLimits{});
    Signal sig{};
    sig.venue_id = 2;
    sig.side = Side::Buy;
    std::strncpy(sig.symbol, "EURUSD", sizeof(sig.symbol) - 1);
    sig.qty = 1;
    sig.reference_price = 1084550000;
    Nanos now = 1;
    bench("RiskManager::validate", iters, [&] {
        risk.validate(sig, 0, 0.0, now);
        now += 1;
    });

    OrderRequest req{};
    req.venue_id = 2;
    req.side = Side::Buy;
    req.qty = 1;
    std::strncpy(req.symbol, "EURUSD", sizeof(req.symbol) - 1);
    std::uint64_t id = 1;
    bench("build_ea_command", iters, [&] {
        const std::string cmd = build_ea_command(req, id++);
        (void)cmd;
    });

    TickBuffer buf;
    bench("TickBuffer push/pop", iters, [&] {
        TickData t{};
        t.bid = 1;
        t.ask = 2;
        buf.push(t);
        TickData o{};
        buf.pop(o);
    });

    std::printf("budget reference: ingest<500ns signal<1us risk<500ns ea-order<1us\n");
    return 0;
}