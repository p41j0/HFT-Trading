#pragma once
// Market data pipeline: lock-free tick transport + minimal FIX 4.4 market-data
// parsing + pluggable transport sources (replay / UDP now, DPDK in Phase 2).
#include "types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace hft {

// ---------------------------------------------------------------------------
// TickBuffer — single-producer / single-consumer lock-free ring buffer.
// Producer = feed thread, consumer = trading thread. Full -> drop (never
// block the feed); empty -> poll (never block the strategy).
// ---------------------------------------------------------------------------
class TickBuffer {
public:
    explicit TickBuffer(std::size_t capacity_pow2 = 1u << 16); // 65536 ticks

    bool push(const TickData& tick) noexcept; // producer side; false = full (dropped)
    bool pop(TickData& out) noexcept;         // consumer side; false = empty

    std::uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
    std::uint64_t pushed() const noexcept { return pushed_.load(std::memory_order_relaxed); }

private:
    static std::size_t next_pow2(std::size_t n) noexcept;

    std::size_t           mask_;
    std::vector<TickData> slots_;
    alignas(64) std::atomic<std::uint64_t> head_{0};    // producer-owned cursor
    alignas(64) std::atomic<std::uint64_t> tail_{0};    // consumer-owned cursor
    alignas(64) std::atomic<std::uint64_t> dropped_{0};
    alignas(64) std::atomic<std::uint64_t> pushed_{0};
};

// ---------------------------------------------------------------------------
// FixMarketDataParser — dependency-free FIX 4.4 market-data parser (L1 only).
// Two formats:
//   1. flat: 55 symbol, 132/133 bid/ask, 134/135 sizes, 52/60 timestamps
//      (replay files, MQL5 EA feeder)
//   2. hftfeed 35=W repeating group (Top of Book): 268 NoMDEntries with
//      269 type (0=bid 1=offer), 270 px, 271 size, 272 date, 273 time
// QuickFIX is deliberately avoided on the hot path.
// ---------------------------------------------------------------------------
class FixMarketDataParser {
public:
    struct Result {
        TickData tick{};
        bool     ok = false;
    };

    Result parse(const char* data, std::size_t len, std::uint32_t venue_id) noexcept;

private:
    std::uint32_t seq_ = 0;
};

// ---------------------------------------------------------------------------
// Transport sources (Phase 1). Each drains available frames into the sink.
// ---------------------------------------------------------------------------
class IMarketDataSource {
public:
    virtual ~IMarketDataSource() = default;

    virtual std::size_t poll(TickBuffer& sink) = 0;      // ticks pushed this call
    virtual bool done() const noexcept { return false; } // replay sources only
};

// Deterministic offline replay: one FIX frame per file line, '|' = SOH,
// '#' = comment. lines_per_poll controls batch size (1 = interleaved demo).
class ReplaySource final : public IMarketDataSource {
public:
    ReplaySource(std::string path, std::uint32_t venue_id, std::size_t lines_per_poll = 1);

    std::size_t poll(TickBuffer& sink) override;
    bool done() const noexcept override { return done_; }

private:
    std::string         path_;
    std::uint32_t       venue_id_;
    std::size_t         lines_per_poll_;
    std::ifstream       in_;
    bool                done_ = false;
    std::string         line_;
    FixMarketDataParser parser_;
};

// Plain non-blocking UDP listener — placeholder until the DPDK backend
// (Linux, Phase 2) replaces the kernel network stack.
class UdpSource final : public IMarketDataSource {
public:
    UdpSource(std::uint16_t port, std::uint32_t venue_id);
    ~UdpSource() override;
    UdpSource(const UdpSource&)            = delete;
    UdpSource& operator=(const UdpSource&) = delete;

    std::size_t poll(TickBuffer& sink) override;

private:
    std::uint16_t       port_;
    std::uint32_t       venue_id_;
    std::intptr_t       fd_ = -1;
    FixMarketDataParser parser_;
};

// Line-oriented TCP listener for price feeders that cannot use UDP —
// e.g. the MQL5 MT5 EA connector (MQL5 sockets are TCP-only). One client
// at a time; one FIX-style frame per line, '|' separators, '\n' terminator.
class TcpSource final : public IMarketDataSource {
public:
    TcpSource(std::uint16_t port, std::uint32_t venue_id);
    ~TcpSource() override;
    TcpSource(const TcpSource&)            = delete;
    TcpSource& operator=(const TcpSource&) = delete;

    std::size_t poll(TickBuffer& sink) override;

private:
    std::uint16_t       port_;
    std::uint32_t       venue_id_;
    std::intptr_t       listen_fd_ = -1;
    std::intptr_t       client_fd_ = -1;
    std::string         acc_;
    FixMarketDataParser parser_;
};

} // namespace hft
