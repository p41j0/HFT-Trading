#pragma once
// L3: compact rolling latency ring for the live "broker slow" verdict.
//
// Tracks a fixed window of accept->deal ("blank spot") samples per engine and
// exposes a p95 so the UI/audit can flag a slow broker without reading the CSV.
// Pure and allocation-free after construction; safe to call from the engine
// thread.

#include <array>
#include <cstddef>
#include <cstdint>

namespace hft {

class BlankSpotRing {
public:
    explicit BlankSpotRing(std::size_t cap = 64) {
        if (cap < 4) cap = 4;
        if (cap > kMax) cap = kMax;
        cap_ = cap;
    }

    // Push one accepted->deal duration in ms (ignored when < 0: not reported).
    void push(std::int32_t blank_ms) noexcept {
        if (blank_ms < 0) return;
        buf_[head_] = blank_ms;
        head_ = (head_ + 1) % cap_;
        if (count_ < cap_) ++count_;
    }

    std::size_t count() const noexcept { return count_; }

    // p95 (nearest-rank) of the current window; 0 when empty.
    std::int32_t p95() const noexcept {
        if (count_ == 0) return 0;
        std::array<std::int32_t, kMax> tmp{};
        for (std::size_t i = 0; i < count_; ++i) tmp[i] = buf_[i];
        // insertion sort on the used prefix (<= cap, cap <= kMax)
        for (std::size_t i = 1; i < count_; ++i) {
            const std::int32_t v = tmp[i];
            std::size_t j = i;
            while (j > 0 && tmp[j - 1] > v) {
                tmp[j] = tmp[j - 1];
                --j;
            }
            tmp[j] = v;
        }
        std::size_t rank = static_cast<std::size_t>(
            static_cast<double>(count_) * 0.95 + 0.999999); // ceil
        if (rank == 0) rank = 1;
        if (rank > count_) rank = count_;
        return tmp[rank - 1];
    }

    // True when the window is warm (>= 8 samples) and p95 exceeds the warning
    // threshold (default 300 ms: accepted->deal is broker-side).
    bool broker_slow(std::int32_t warn_ms = 300, std::size_t warm = 8) const
        noexcept {
        return count_ >= warm && p95() > warn_ms;
    }

private:
    static constexpr std::size_t kMax = 256;
    std::array<std::int32_t, kMax> buf_{};
    std::size_t cap_ = 64;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
};

} // namespace hft
