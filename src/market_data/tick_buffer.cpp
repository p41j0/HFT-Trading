#include "hft/market_data.hpp"

namespace hft {

std::size_t TickBuffer::next_pow2(std::size_t n) noexcept {
    std::size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

TickBuffer::TickBuffer(std::size_t capacity_pow2)
    : mask_(next_pow2(capacity_pow2) - 1), slots_(mask_ + 1) {}

bool TickBuffer::push(const TickData& tick) noexcept {
    const auto h = head_.load(std::memory_order_relaxed);
    if (h - tail_.load(std::memory_order_acquire) > mask_) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false; // full: drop instead of blocking the feed thread
    }
    slots_[h & mask_] = tick;
    head_.store(h + 1, std::memory_order_release);
    pushed_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool TickBuffer::pop(TickData& out) noexcept {
    const auto t = tail_.load(std::memory_order_relaxed);
    if (t >= head_.load(std::memory_order_acquire)) return false;
    out = slots_[t & mask_];
    tail_.store(t + 1, std::memory_order_release);
    return true;
}

} // namespace hft
