#pragma once
// Real-time feature store (roadmap #4): O(1) rolling features over best
// quotes, shared by the ML alpha strategies and the research tools.
//
// Features (fixed-size array, no allocation):
//   0 deviation of mid from the rolling mean, in points
//   1 momentum over 1 tick, points
//   2 momentum over 3 ticks, points
//   3 momentum over 7 ticks, points
//   4 last tick direction (-1/0/+1)
//   5 current spread in points
// The compute path is a few arithmetic ops; the roadmap KPI is <2 us and the
// benchmark suite asserts the budget on the build machine.
//
// Window: the rolling mean/back-references use `window` ticks (default 64,
// clamped to [8, kMaxWindow]). A strategy may size it to its own horizon.
//
// Warmup correctness: while the ring is not yet full, a back-reference `k`
// ticks is only valid when `k < count_`. Earlier this only rejected `k >
// count_`, so `ago(1)` on the very first tick read an unwritten slot (0) and
// reported a huge momentum of `(mid - 0) / point_px` — a spurious signal
// spike at startup. The guard is now `k >= count_` and such features are 0.
#include "types.hpp"

#include <array>
#include <cstddef>

namespace hft {

class FeatureStore {
public:
    static constexpr std::size_t kMaxWindow = 256;
    static constexpr std::size_t kCount     = 6;

    explicit FeatureStore(std::size_t window = 64) {
        set_window(window);
        reset();
    }

    void set_window(std::size_t window) {
        window_ = window < 8 ? 8 : (window > kMaxWindow ? kMaxWindow : window);
        reset();
    }

    std::size_t window() const noexcept { return window_; }

    void reset() {
        count_ = 0;
        idx_ = 0;
        sum_ = 0.0;
        prev_mid_ = 0;
        spread_ = 0;
        direction_ = 0.0;
        mids_.fill(0);
    }

    // tick: any symbol's best quote; point_px used to convert to points.
    void on_tick(Px bid, Px ask, Px point_px) {
        point_px_ = point_px > 0 ? point_px : 1;
        if (bid <= 0 || ask <= 0 || ask < bid) return;
        const Px mid = (bid + ask) / 2;
        if (prev_mid_ != 0) {
            direction_ = mid > prev_mid_ ? 1.0 : (mid < prev_mid_ ? -1.0 : 0.0);
        }
        prev_mid_ = mid;
        spread_ = ask - bid;
        if (count_ < window_) {
            mids_[count_] = mid;
            sum_ += static_cast<double>(mid);
            ++count_;
            idx_ = count_ % window_;
        } else {
            sum_ -= static_cast<double>(mids_[idx_]);
            mids_[idx_] = mid;
            sum_ += static_cast<double>(mid);
            idx_ = (idx_ + 1) % window_;
        }
    }

    double mean_mid() const {
        return count_ > 0 ? sum_ / static_cast<double>(count_) : 0.0;
    }

    // Newest mid-price (0 before the first tick).
    Px last_mid() const noexcept {
        if (count_ == 0) return 0;
        return mids_[(idx_ + window_ - 1) % window_];
    }

    // out[kCount]; returns the number of valid features (0 before the first
    // tick, features degrade gracefully when history is short).
    std::size_t features(double* out) const {
        if (out == nullptr) return 0;
        for (std::size_t i = 0; i < kCount; ++i) out[i] = 0.0;
        if (count_ == 0) return 0;
        const double mean = mean_mid();
        const std::size_t last_pos = (idx_ + window_ - 1) % window_;
        const Px last = mids_[last_pos];
        out[0] = static_cast<double>(last - static_cast<Px>(mean)) /
                 static_cast<double>(point_px_);
        // `ago(k)` = signed move over k ticks. Valid only once at least k+1
        // ticks are buffered (i.e. k < count_); otherwise neutral 0.
        const auto ago = [&](std::size_t k) -> double {
            if (k >= count_) return 0.0;
            const std::size_t pos = (last_pos + window_ - k) % window_;
            return static_cast<double>(last - mids_[pos]) /
                   static_cast<double>(point_px_);
        };
        out[1] = ago(1);
        out[2] = ago(3);
        out[3] = ago(7);
        out[4] = direction_;
        out[5] = static_cast<double>(spread_) / static_cast<double>(point_px_);
        return kCount;
    }

    std::size_t count() const noexcept { return count_; }

private:
    std::array<Px, kMaxWindow> mids_{};
    std::size_t count_ = 0;
    std::size_t idx_ = 0;
    std::size_t window_ = 64;
    double sum_ = 0.0;
    Px prev_mid_ = 0;
    Px spread_ = 0;
    double direction_ = 0.0;
    Px point_px_ = 1;
};

} // namespace hft
