#include "hft/gap_engine.hpp"

#include "hft/config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace hft {
namespace {

constexpr std::size_t kMaxSamples = 4096;

std::string key_for(const std::string& prefix, const char* name) {
    return prefix + "gap_" + name;
}

std::string pick_str(const std::string& raw, const std::string& prefix,
                     const char* name, const std::string& base) {
    const std::string missing = "@missing@";
    const std::string local = lookup_str(raw, key_for(prefix, name), missing);
    if (local != missing) return local;
    if (!prefix.empty()) {
        const std::string global =
            lookup_str(raw, key_for(std::string(), name), missing);
        if (global != missing) return global;
    }
    return base;
}

std::string lower_copy(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

bool parse_bool_text(const std::string& text, bool base, bool* out) {
    if (text.empty()) {
        *out = base;
        return true;
    }
    if (text == "1" || text == "true" || text == "yes" || text == "on") {
        *out = true;
        return true;
    }
    if (text == "0" || text == "false" || text == "no" || text == "off") {
        *out = false;
        return true;
    }
    return false;
}

Px mid_of(const TickData& tick) noexcept {
    return (tick.bid + tick.ask) / 2;
}

Px median_of(std::vector<Px> values) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    if ((n % 2) != 0) return values[n / 2];
    return (values[n / 2 - 1] + values[n / 2]) / 2;
}

bool in_range(double v, double lo, double hi) {
    return std::isfinite(v) && v >= lo && v <= hi;
}

// Points to Px, rounded half away from zero.
Px points_to_px(double points, std::int64_t point_px) {
    return static_cast<Px>(
        std::llround(points * static_cast<double>(point_px)));
}

} // namespace

const char* gap_block_name(GapBlock block) noexcept {
    switch (block) {
    case GapBlock::None:            return "none";
    case GapBlock::NoQuotes:        return "no quotes";
    case GapBlock::BadFast:         return "bad fast data";
    case GapBlock::BadSlow:         return "bad slow data";
    case GapBlock::FrozenFast:      return "fast feed frozen";
    case GapBlock::FrozenSlow:      return "slow feed frozen";
    case GapBlock::FastSpread:      return "fast spread";
    case GapBlock::SlowSpread:      return "slow spread";
    case GapBlock::AvgFastSpread:   return "avg fast spread";
    case GapBlock::AvgSlowSpread:   return "avg slow spread";
    case GapBlock::FastCoefWaiting: return "fast coef waiting";
    case GapBlock::FastCoef:        return "fast coef";
    case GapBlock::GapFastWaiting:  return "gap fast waiting";
    case GapBlock::GapFast:         return "gap fast";
    case GapBlock::Tps:             return "min tps";
    case GapBlock::SlowJump:        return "slow jump";
    case GapBlock::ShiftWaiting:    return "shift waiting";
    case GapBlock::Confirm:         return "gap confirmation";
    }
    return "unknown";
}

void GapEngine::SpreadWindow::push(Px v, int cap) {
    values.push_back(v);
    sum += v;
    const std::size_t limit =
        cap > 0 ? static_cast<std::size_t>(cap) : std::size_t{1};
    while (values.size() > limit) {
        sum -= values.front();
        values.pop_front();
    }
}

double GapEngine::SpreadWindow::avg_points(
    std::int64_t point_px) const noexcept {
    if (values.empty() || point_px <= 0) return 0.0;
    return static_cast<double>(sum) /
           static_cast<double>(values.size()) /
           static_cast<double>(point_px);
}

void GapEngine::configure(const GapEngineConfig& config) {
    config_ = config;
    reset();
}

void GapEngine::reset() {
    shift_samples_.clear();
    coef_samples_.clear();
    fast_mids_.clear();
    fast_spread_.values.clear();
    fast_spread_.sum = 0;
    slow_spread_.values.clear();
    slow_spread_.sum = 0;
    fast_ticks_.clear();
    last_fast_ns_ = 0;
    last_slow_ns_ = 0;
    bad_fast_ = 0;
    bad_slow_ = 0;
    good_fast_ = 0;
    good_slow_ = 0;
    fast_blocked_ = false;
    slow_blocked_ = false;
    last_slow_mid_ = 0;
    last_slow_mid_ns_ = 0;
    slow_jump_until_ns_ = 0;
    confirm_buy_since_ns_ = 0;
    confirm_sell_since_ns_ = 0;
    auto_shift_bid_px_ = 0;
    auto_shift_ask_px_ = 0;
    shift_bid_px_ = 0;
    shift_ask_px_ = 0;
    shift_ready_ = false;
    suppress_next_shift_sample_ = false;
    last_fast_coef_ = 0.0;
    last_block_ = GapBlock::None;
}

bool GapEngine::valid_quote(const TickData& tick) const noexcept {
    return tick.bid > 0 && tick.ask > 0 && tick.ask >= tick.bid;
}

bool GapEngine::quote_bad(const TickData& tick,
                          std::int64_t point_px) const noexcept {
    if (!valid_quote(tick)) return true;
    const double max_spread_points = config_.bad_data_max_spread_points;
    return max_spread_points > 0.0 && point_px > 0 &&
           static_cast<double>(tick.ask - tick.bid) >
               max_spread_points * static_cast<double>(point_px);
}

bool GapEngine::frozen_fast(Nanos now) const noexcept {
    return config_.freeze_ms > 0 && last_fast_ns_ != 0 &&
           now - last_fast_ns_ >
               static_cast<Nanos>(config_.freeze_ms) * 1000000LL;
}

bool GapEngine::frozen_slow(Nanos now) const noexcept {
    return config_.freeze_ms > 0 && last_slow_ns_ != 0 &&
           now - last_slow_ns_ >
               static_cast<Nanos>(config_.freeze_ms) * 1000000LL;
}

void GapEngine::prune_tps(Nanos now) {
    if (config_.tps_window_ms <= 0) return;
    const Nanos cutoff =
        now - static_cast<Nanos>(config_.tps_window_ms) * 1000000LL;
    while (!fast_ticks_.empty() && fast_ticks_.front() < cutoff)
        fast_ticks_.pop_front();
}

double GapEngine::tps(Nanos now) const noexcept {
    if (config_.tps_window_ms <= 0) return 0.0;
    const Nanos cutoff =
        now - static_cast<Nanos>(config_.tps_window_ms) * 1000000LL;
    std::size_t n = 0;
    for (auto it = fast_ticks_.rbegin();
         it != fast_ticks_.rend() && *it >= cutoff; ++it)
        ++n;
    return static_cast<double>(n) * 1000.0 /
           static_cast<double>(config_.tps_window_ms);
}

bool GapEngine::accept_fast(const TickData& tick, Nanos now,
                            std::int64_t point_px) {
    if (config_.bad_data_limit <= 0) {
        last_fast_ns_ = now;
    } else if (quote_bad(tick, point_px)) {
        ++bad_fast_;
        good_fast_ = 0;
        if (bad_fast_ >= config_.bad_data_limit) fast_blocked_ = true;
        return false;
    } else {
        bad_fast_ = 0;
        ++good_fast_;
        if (fast_blocked_) {
            if (good_fast_ < config_.bad_data_limit) return false;
            fast_blocked_ = false;
        }
        last_fast_ns_ = now;
    }
    fast_ticks_.push_back(now);
    prune_tps(now);
    while (fast_ticks_.size() > kMaxSamples) fast_ticks_.pop_front();
    fast_spread_.push(tick.ask - tick.bid, config_.avg_spread_ticks);
    fast_mids_.emplace_back(now, mid_of(tick));
    while (fast_mids_.size() > kMaxSamples) fast_mids_.pop_front();
    return true;
}

bool GapEngine::accept_slow(const TickData& tick, Nanos now,
                            std::int64_t point_px) {
    if (config_.bad_data_limit <= 0) {
        last_slow_ns_ = now;
    } else if (quote_bad(tick, point_px)) {
        ++bad_slow_;
        good_slow_ = 0;
        if (bad_slow_ >= config_.bad_data_limit) slow_blocked_ = true;
        return false;
    } else {
        bad_slow_ = 0;
        ++good_slow_;
        if (slow_blocked_) {
            if (good_slow_ < config_.bad_data_limit) return false;
            slow_blocked_ = false;
        }
        last_slow_ns_ = now;
    }
    const Px mid = mid_of(tick);
    if (config_.slow_jump_points > 0.0 &&
        config_.slow_jump_cooldown_ms > 0 &&
        point_px > 0 &&
        last_slow_mid_ns_ != 0 &&
        now - last_slow_mid_ns_ <=
            static_cast<Nanos>(config_.slow_jump_ms) * 1000000LL) {
        const double move_points =
            std::fabs(static_cast<double>(mid - last_slow_mid_)) /
            static_cast<double>(point_px);
        if (move_points >= config_.slow_jump_points) {
            slow_jump_until_ns_ =
                now + static_cast<Nanos>(config_.slow_jump_cooldown_ms) *
                          1000000LL;
            suppress_next_shift_sample_ = true;
        }
    }
    last_slow_mid_ = mid;
    last_slow_mid_ns_ = now;
    slow_spread_.push(tick.ask - tick.bid, config_.avg_spread_ticks);
    return true;
}

void GapEngine::sample_shift(const TickData& fast, const TickData& slow,
                             Nanos now) {
    if (suppress_next_shift_sample_) {
        suppress_next_shift_sample_ = false;
        return;
    }
    PairSample s{};
    s.ts = now;
    s.fast_bid = fast.bid;
    s.fast_ask = fast.ask;
    s.slow_bid = slow.bid;
    s.slow_ask = slow.ask;
    shift_samples_.push_back(s);
    coef_samples_.push_back(s);
    while (shift_samples_.size() > kMaxSamples)
        shift_samples_.pop_front();
    prune_coef();
    prune_shift(now);
    update_shift(now);
}

void GapEngine::prune_shift(Nanos now) {
    if (config_.auto_shift == GapEngineConfig::AutoShiftMode::Ticks)
        return;
    const Nanos cutoff =
        now - static_cast<Nanos>(config_.auto_shift_ms) * 1000000LL;
    while (!shift_samples_.empty() && shift_samples_.front().ts < cutoff)
        shift_samples_.pop_front();
}

void GapEngine::prune_coef() {
    const std::size_t keep = config_.fast_coef_period > 0
                                 ? static_cast<std::size_t>(
                                       config_.fast_coef_period)
                                 : std::size_t{1};
    while (coef_samples_.size() > keep) coef_samples_.pop_front();
}

bool GapEngine::coef_ready() const noexcept {
    return coef_samples_.size() >= 2;
}

void GapEngine::update_shift(Nanos now) {
    (void)now;
    shift_ready_ = false;
    auto_shift_bid_px_ = 0;
    auto_shift_ask_px_ = 0;
    if (shift_samples_.empty() ||
        config_.auto_shift == GapEngineConfig::AutoShiftMode::Off)
        return;

    std::size_t begin = 0;
    const std::size_t end = shift_samples_.size();
    if (config_.auto_shift == GapEngineConfig::AutoShiftMode::Ticks ||
        config_.auto_shift == GapEngineConfig::AutoShiftMode::Both) {
        const std::size_t want =
            config_.auto_shift_ticks > 0
                ? static_cast<std::size_t>(config_.auto_shift_ticks)
                : std::size_t{1};
        if (end > want) begin = end - want;
    }
    const std::size_t count = end - begin;
    if (count == 0) return;

    if (config_.shift_wait_filled) {
        if (config_.auto_shift == GapEngineConfig::AutoShiftMode::Ticks &&
            count < static_cast<std::size_t>(config_.auto_shift_ticks))
            return;
        if (config_.auto_shift == GapEngineConfig::AutoShiftMode::Time ||
            config_.auto_shift == GapEngineConfig::AutoShiftMode::Both) {
            const Nanos span =
                shift_samples_.back().ts - shift_samples_[begin].ts;
            if (span <
                static_cast<Nanos>(config_.auto_shift_ms) * 1000000LL)
                return;
        }
        if (count < 2) return;
    }

    std::vector<Px> mids;
    std::vector<Px> bids;
    std::vector<Px> asks;
    mids.reserve(count);
    bids.reserve(count);
    asks.reserve(count);
    for (std::size_t i = begin; i < end; ++i) {
        const PairSample& s = shift_samples_[i];
        const Px fmid = (s.fast_bid + s.fast_ask) / 2;
        const Px smid = (s.slow_bid + s.slow_ask) / 2;
        mids.push_back(fmid - smid);
        bids.push_back(s.fast_bid - s.slow_bid);
        asks.push_back(s.fast_ask - s.slow_ask);
    }
    if (config_.auto_shift_method ==
        GapEngineConfig::ShiftMethod::BidAsk) {
        auto_shift_bid_px_ = median_of(std::move(bids));
        auto_shift_ask_px_ = median_of(std::move(asks));
    } else {
        auto_shift_bid_px_ = median_of(std::move(mids));
        auto_shift_ask_px_ = auto_shift_bid_px_;
    }
    shift_ready_ = true;
}

double GapEngine::avg_fast_spread_points(
    std::int64_t point_px) const noexcept {
    return fast_spread_.avg_points(point_px);
}

double GapEngine::avg_slow_spread_points(
    std::int64_t point_px) const noexcept {
    return slow_spread_.avg_points(point_px);
}

bool GapEngine::exit_allowed(const TickData& fast, const TickData& slow,
                             std::int64_t point_px) const noexcept {
    if (point_px <= 0) return true;
    const double fast_spread =
        static_cast<double>(fast.ask - fast.bid) /
        static_cast<double>(point_px);
    const double slow_spread =
        static_cast<double>(slow.ask - slow.bid) /
        static_cast<double>(point_px);
    if (config_.exit_max_fast_spread_points > 0.0 &&
        fast_spread > config_.exit_max_fast_spread_points)
        return false;
    if (config_.exit_max_slow_spread_points > 0.0 &&
        slow_spread > config_.exit_max_slow_spread_points)
        return false;
    const double avg_fast =
        fast_spread_.avg_points(point_px);
    const double avg_slow =
        slow_spread_.avg_points(point_px);
    if (config_.exit_max_avg_fast_spread_points > 0.0 &&
        avg_fast > config_.exit_max_avg_fast_spread_points)
        return false;
    if (config_.exit_max_avg_slow_spread_points > 0.0 &&
        avg_slow > config_.exit_max_avg_slow_spread_points)
        return false;
    // Adaptive exit spike guard: allow exit while the spread is within
    // exit_ratio * its rolling average (looser than entry so a position is
    // never trapped, but still avoids dumping into a monstrous spike).
    if (config_.exit_max_fast_spread_ratio > 0.0 && avg_fast > 0.0 &&
        fast_spread > config_.exit_max_fast_spread_ratio * avg_fast)
        return false;
    if (config_.exit_max_slow_spread_ratio > 0.0 && avg_slow > 0.0 &&
        slow_spread > config_.exit_max_slow_spread_ratio * avg_slow)
        return false;
    return true;
}

GapEval GapEngine::evaluate(const TickData& fast, const TickData& slow,
                            std::int64_t point_px,
                            std::int64_t min_gap_points,
                            double commission_points, int signal_mode,
                            bool use_microprice, Nanos now) {
    GapEval out{};
    last_block_ = GapBlock::None;
    if (point_px <= 0) {
        last_block_ = GapBlock::NoQuotes;
        out.block = last_block_;
        return out;
    }
    prune_tps(now);

    out.tps = tps(now);
    out.fast_spread_points =
        static_cast<double>(fast.ask - fast.bid) /
        static_cast<double>(point_px);
    out.slow_spread_points =
        static_cast<double>(slow.ask - slow.bid) /
        static_cast<double>(point_px);
    out.avg_fast_spread_points = avg_fast_spread_points(point_px);
    out.avg_slow_spread_points = avg_slow_spread_points(point_px);
    out.fast_coef = last_fast_coef_;

    GapBlock block = GapBlock::None;
    if (last_fast_ns_ == 0 || last_slow_ns_ == 0) {
        block = GapBlock::NoQuotes;
    } else if (fast_blocked_) {
        block = GapBlock::BadFast;
    } else if (slow_blocked_) {
        block = GapBlock::BadSlow;
    } else if (frozen_fast(now)) {
        block = GapBlock::FrozenFast;
    } else if (frozen_slow(now)) {
        block = GapBlock::FrozenSlow;
    } else if (now < slow_jump_until_ns_) {
        block = GapBlock::SlowJump;
    }

    const Px manual_bid =
        points_to_px(config_.shift_bid_points, point_px);
    const Px manual_ask =
        points_to_px(config_.shift_ask_points, point_px);
    if (config_.auto_shift != GapEngineConfig::AutoShiftMode::Off) {
        if (!shift_ready_) update_shift(now);
        if (!shift_ready_ && config_.shift_wait_filled)
            block = GapBlock::ShiftWaiting;
        shift_bid_px_ = auto_shift_bid_px_ + manual_bid;
        shift_ask_px_ = auto_shift_ask_px_ + manual_ask;
    } else {
        shift_bid_px_ = manual_bid;
        shift_ask_px_ = manual_ask;
    }
    out.shift_bid_px = shift_bid_px_;
    out.shift_ask_px = shift_ask_px_;
    if (block != GapBlock::None) {
        out.block = block;
        last_block_ = block;
        return out;
    }

    const Px fast_bid = fast.bid - shift_bid_px_;
    const Px fast_ask = fast.ask - shift_ask_px_;
    const Px slow_bid = slow.bid;
    const Px slow_ask = slow.ask;
    out.buy_gap_px = fast_bid - slow_ask;
    out.sell_gap_px = fast_ask - slow_bid;

    Px buy_gap_px = out.buy_gap_px;
    Px sell_gap_px = out.sell_gap_px;
    if (signal_mode == 0) {
        const Px fast_mid =
            use_microprice && fast.micro_price > 0
                ? fast.micro_price -
                      (shift_bid_px_ + shift_ask_px_) / 2
                : (fast_bid + fast_ask) / 2;
        const Px slow_mid =
            use_microprice && slow.micro_price > 0
                ? slow.micro_price
                : (slow_bid + slow_ask) / 2;
        buy_gap_px = fast_mid - slow_mid;
        sell_gap_px = buy_gap_px;
    }
    out.buy_gap_px = buy_gap_px;
    out.sell_gap_px = sell_gap_px;

    const Px slow_spread_px = slow_ask - slow_bid;
    out.threshold_px =
        (min_gap_points + slow_spread_px / point_px) * point_px +
        static_cast<Px>(std::llround(
            commission_points * static_cast<double>(point_px)));
    if (out.threshold_px < point_px) out.threshold_px = point_px;
    out.buy_gap_points = static_cast<double>(buy_gap_px) /
                         static_cast<double>(point_px);
    out.sell_gap_points = static_cast<double>(sell_gap_px) /
                          static_cast<double>(point_px);
    out.threshold_points =
        static_cast<double>(out.threshold_px) /
        static_cast<double>(point_px);

    const bool buy_candidate = buy_gap_px >= out.threshold_px;
    const bool sell_candidate = sell_gap_px <= -out.threshold_px;

    // FastCoef: share of the gap move over the period that came from the
    // fast feed. Displayed even when the filter is off.
    const std::size_t period =
        config_.fast_coef_period > 0
            ? static_cast<std::size_t>(config_.fast_coef_period)
            : std::size_t{2};
    const auto calc_coef = [](const PairSample& a,
                              const PairSample& b) {
        const Px df = (b.fast_bid + b.fast_ask) / 2 -
                      (a.fast_bid + a.fast_ask) / 2;
        const Px ds = (b.slow_bid + b.slow_ask) / 2 -
                      (a.slow_bid + a.slow_ask) / 2;
        const double af = std::fabs(static_cast<double>(df));
        const double as = std::fabs(static_cast<double>(ds));
        return (af + as) > 0.0 ? af / (af + as): 0.0;
    };
    if (coef_samples_.size() >= 2) {
        const PairSample& first =
            config_.shift_wait_filled &&
                    coef_samples_.size() > period
                ? coef_samples_[coef_samples_.size() - period]
                : coef_samples_.front();
        last_fast_coef_ = calc_coef(first, coef_samples_.back());
    } else {
        last_fast_coef_ = 0.0;
    }
    out.fast_coef = last_fast_coef_;
    if (config_.min_fast_coef > 0.0 && block == GapBlock::None) {
        const bool enough = config_.shift_wait_filled
                                ? coef_samples_.size() >= period
                                : coef_ready();
        if (!enough)
            block = GapBlock::FastCoefWaiting;
        else if (last_fast_coef_ < config_.min_fast_coef)
            block = GapBlock::FastCoef;
    }

    if (block == GapBlock::None) {
        if (config_.max_fast_spread_points > 0.0 &&
            out.fast_spread_points > config_.max_fast_spread_points)
            block = GapBlock::FastSpread;
        else if (config_.max_slow_spread_points > 0.0 &&
                 out.slow_spread_points > config_.max_slow_spread_points)
            block = GapBlock::SlowSpread;
        else if (config_.max_avg_fast_spread_points > 0.0 &&
                 out.avg_fast_spread_points >
                     config_.max_avg_fast_spread_points)
            block = GapBlock::AvgFastSpread;
        else if (config_.max_avg_slow_spread_points > 0.0 &&
                 out.avg_slow_spread_points >
                     config_.max_avg_slow_spread_points)
            block = GapBlock::AvgSlowSpread;
        // ADAPTIVE spike guard: current spread vs its own rolling average. A
        // ratio is symbol-independent, so this catches news/open spikes on any
        // instrument without per-symbol point tuning.
        else if (config_.max_fast_spread_ratio > 0.0 &&
                 out.avg_fast_spread_points > 0.0 &&
                 out.fast_spread_points >
                     config_.max_fast_spread_ratio *
                         out.avg_fast_spread_points)
            block = GapBlock::FastSpread;
        else if (config_.max_slow_spread_ratio > 0.0 &&
                 out.avg_slow_spread_points > 0.0 &&
                 out.slow_spread_points >
                     config_.max_slow_spread_ratio *
                         out.avg_slow_spread_points)
            block = GapBlock::SlowSpread;
    }
    if (block == GapBlock::None && config_.min_tps > 0.0 &&
        out.tps < config_.min_tps)
        block = GapBlock::Tps;

    bool buy_confirmed = true;
    bool sell_confirmed = true;
    if (config_.gap_confirm_ms > 0) {
        const Px confirm_px =
            config_.gap_confirm_points > 0.0
                ? points_to_px(config_.gap_confirm_points, point_px)
                : out.threshold_px;
        const Nanos need_ns =
            static_cast<Nanos>(config_.gap_confirm_ms) * 1000000LL;
        if (buy_gap_px >= confirm_px) {
            if (confirm_buy_since_ns_ == 0)
                confirm_buy_since_ns_ = now;
            buy_confirmed = now - confirm_buy_since_ns_ >= need_ns;
        } else {
            confirm_buy_since_ns_ = 0;
            buy_confirmed = false;
        }
        if (-sell_gap_px >= confirm_px) {
            if (confirm_sell_since_ns_ == 0)
                confirm_sell_since_ns_ = now;
            sell_confirmed = now - confirm_sell_since_ns_ >= need_ns;
        } else {
            confirm_sell_since_ns_ = 0;
            sell_confirmed = false;
        }
    }

    if (block == GapBlock::None &&
        config_.min_gap_fast_points > 0.0 &&
        (buy_candidate || sell_candidate)) {
        const std::size_t need =
            static_cast<std::size_t>(config_.gap_fast_ticks > 0
                                         ? config_.gap_fast_ticks
                                         : 1) +
            1;
        const bool ready = fast_mids_.size() >= need;
        if (!ready) {
            block = GapBlock::GapFastWaiting;
        } else {
            const Px fast_mid =
                use_microprice && fast.micro_price > 0
                    ? fast.micro_price
                    : (fast.bid + fast.ask) / 2;
            const Px limit = points_to_px(
                config_.min_gap_fast_points, point_px);
            const Px move =
                fast_mid - fast_mids_[fast_mids_.size() - need].second;
            if (buy_candidate && move < limit)
                block = GapBlock::GapFast;
            else if (sell_candidate && move > -limit)
                block = GapBlock::GapFast;
        }
    }

    if (block == GapBlock::None && buy_candidate && !buy_confirmed)
        block = GapBlock::Confirm;
    if (block == GapBlock::None && sell_candidate && !sell_confirmed)
        block = GapBlock::Confirm;

    out.buy_ok = block == GapBlock::None && buy_candidate;
    out.sell_ok = block == GapBlock::None && sell_candidate;
    out.block = block;
    last_block_ = block;
    return out;
}

bool load_gap_engine_config(const std::string& raw,
                            const std::string& prefix,
                            const GapEngineConfig& base,
                            GapEngineConfig& out,
                            std::string* error) {
    using Auto = GapEngineConfig::AutoShiftMode;
    using Method = GapEngineConfig::ShiftMethod;

    const auto fail = [&](const std::string& text) {
        if (error != nullptr) *error = text;
        return false;
    };
    const auto trim_copy = [](const std::string& s) {
        const std::size_t b = s.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) return std::string();
        const std::size_t e = s.find_last_not_of(" \t\r\n");
        return s.substr(b, e - b + 1);
    };
    bool ok = true;
    const auto num = [&](const char* name, double def) {
        const std::string missing = "@missing@";
        const std::string value = pick_str(raw, prefix, name, missing);
        if (value == missing) return def;
        char* end = nullptr;
        const double parsed = std::strtod(value.c_str(), &end);
        if (end == nullptr || *end != '\0' || !std::isfinite(parsed)) {
            ok = false;
            if (error != nullptr)
                *error = std::string("gap_") + name + " must be a number";
            return def;
        }
        return parsed;
    };
    const auto text = [&](const char* name,
                          const std::string& def) {
        return lower_copy(
            trim_copy(pick_str(raw, prefix, name, def)));
    };
    const auto pick_int = [&](const char* name, int def) {
        return static_cast<int>(std::llround(
            num(name, static_cast<double>(def))));
    };
    const auto pick_switch = [&](const char* name, bool def) {
        const std::string t = text(name, def ? "1" : "0");
        bool v = def;
        if (!parse_bool_text(t, def, &v)) return -1;
        return v ? 1 : 0;
    };

    GapEngineConfig c = base;

    const std::string auto_text = text("auto_shift", "");
    if (!auto_text.empty()) {
        if (auto_text == "0" || auto_text == "off" ||
            auto_text == "none")
            c.auto_shift = Auto::Off;
        else if (auto_text == "1" || auto_text == "ticks" ||
                 auto_text == "tick")
            c.auto_shift = Auto::Ticks;
        else if (auto_text == "2" || auto_text == "time" ||
                 auto_text == "ms")
            c.auto_shift = Auto::Time;
        else if (auto_text == "3" || auto_text == "both")
            c.auto_shift = Auto::Both;
        else {
            ok = false;
            if (error != nullptr)
                *error = "gap_auto_shift must be off|ticks|time|both";
        }
    }

    const std::string method_text =
        text("auto_shift_method", "");
    if (!method_text.empty()) {
        if (method_text == "0" || method_text == "median" ||
            method_text == "mid")
            c.auto_shift_method = Method::Median;
        else if (method_text == "1" || method_text == "bidask" ||
                 method_text == "bid-ask" ||
                 method_text == "bid_ask")
            c.auto_shift_method = Method::BidAsk;
        else {
            ok = false;
            if (error != nullptr)
                *error = "gap_auto_shift_method must be median|bidask";
        }
    }

    c.auto_shift_ticks = pick_int("auto_shift_ticks",
                                 c.auto_shift_ticks);
    c.auto_shift_ms = pick_int("auto_shift_ms", c.auto_shift_ms);
    c.shift_bid_points =
        num("shift_bid_points", c.shift_bid_points);
    c.shift_ask_points =
        num("shift_ask_points", c.shift_ask_points);
    c.avg_spread_ticks =
        pick_int("avg_spread_ticks", c.avg_spread_ticks);
    c.max_fast_spread_points =
        num("max_fast_spread_points", c.max_fast_spread_points);
    c.max_slow_spread_points =
        num("max_slow_spread_points", c.max_slow_spread_points);
    c.max_avg_fast_spread_points =
        num("max_avg_fast_spread_points",
            c.max_avg_fast_spread_points);
    c.max_avg_slow_spread_points =
        num("max_avg_slow_spread_points",
            c.max_avg_slow_spread_points);
    c.exit_max_fast_spread_points =
        num("exit_max_fast_spread_points",
            c.exit_max_fast_spread_points);
    c.exit_max_slow_spread_points =
        num("exit_max_slow_spread_points",
            c.exit_max_slow_spread_points);
    c.exit_max_avg_fast_spread_points =
        num("exit_max_avg_fast_spread_points",
            c.exit_max_avg_fast_spread_points);
    c.exit_max_avg_slow_spread_points =
        num("exit_max_avg_slow_spread_points",
            c.exit_max_avg_slow_spread_points);
    // Adaptive spike ratios (scale-free; default on). Validate via num(); a
    // negative value is meaningless so clamp-at-0 disables it.
    c.max_fast_spread_ratio =
        num("max_fast_spread_ratio", c.max_fast_spread_ratio);
    c.max_slow_spread_ratio =
        num("max_slow_spread_ratio", c.max_slow_spread_ratio);
    c.exit_max_fast_spread_ratio =
        num("exit_max_fast_spread_ratio", c.exit_max_fast_spread_ratio);
    c.exit_max_slow_spread_ratio =
        num("exit_max_slow_spread_ratio", c.exit_max_slow_spread_ratio);
    if (c.max_fast_spread_ratio < 0.0) c.max_fast_spread_ratio = 0.0;
    if (c.max_slow_spread_ratio < 0.0) c.max_slow_spread_ratio = 0.0;
    if (c.exit_max_fast_spread_ratio < 0.0) c.exit_max_fast_spread_ratio = 0.0;
    if (c.exit_max_slow_spread_ratio < 0.0) c.exit_max_slow_spread_ratio = 0.0;
    c.fast_coef_period =
        pick_int("fast_coef_period", c.fast_coef_period);
    c.min_fast_coef = num("min_fast_coef", c.min_fast_coef);
    c.min_gap_fast_points =
        num("min_gap_fast_points", c.min_gap_fast_points);
    c.gap_fast_ticks =
        pick_int("fast_ticks", c.gap_fast_ticks);
    c.min_tps = num("min_tps", c.min_tps);
    c.tps_window_ms =
        pick_int("tps_window_ms", c.tps_window_ms);
    c.gap_confirm_ms =
        pick_int("confirm_ms", c.gap_confirm_ms);
    c.gap_confirm_points =
        num("confirm_points", c.gap_confirm_points);
    c.slow_jump_points =
        num("slow_jump_points", c.slow_jump_points);
    c.slow_jump_ms =
        pick_int("slow_jump_ms", c.slow_jump_ms);
    c.slow_jump_cooldown_ms =
        pick_int("slow_jump_cooldown_ms",
                 c.slow_jump_cooldown_ms);
    c.bad_data_limit =
        pick_int("bad_data_limit", c.bad_data_limit);
    c.bad_data_max_spread_points =
        num("bad_data_max_spread_points",
            c.bad_data_max_spread_points);
    c.freeze_ms = pick_int("freeze_ms", c.freeze_ms);

    const int sw =
        pick_switch("shift_wait_filled", c.shift_wait_filled);
    if (sw < 0) {
        ok = false;
        if (error != nullptr)
            *error = "gap_shift_wait_filled must be 0|1";
    } else {
        c.shift_wait_filled = sw != 0;
    }

    if (!ok) return false;
    if (!in_range(c.auto_shift_ticks, 1.0, 4000.0))
        return fail("gap_auto_shift_ticks must be 1..4000");
    if (!in_range(c.auto_shift_ms, 1.0, 86400000.0))
        return fail("gap_auto_shift_ms must be 1..86400000");
    if (!in_range(c.shift_bid_points, -100000.0, 100000.0) ||
        !in_range(c.shift_ask_points, -100000.0, 100000.0))
        return fail("gap_shift_*_points must be -100000..100000");
    if (!in_range(c.avg_spread_ticks, 1.0, 4000.0))
        return fail("gap_avg_spread_ticks must be 1..4000");
    if (!in_range(c.max_fast_spread_points, 0.0, 1000000.0) ||
        !in_range(c.max_slow_spread_points, 0.0, 1000000.0) ||
        !in_range(c.max_avg_fast_spread_points, 0.0, 1000000.0) ||
        !in_range(c.max_avg_slow_spread_points, 0.0, 1000000.0) ||
        !in_range(c.exit_max_fast_spread_points, 0.0, 1000000.0) ||
        !in_range(c.exit_max_slow_spread_points, 0.0, 1000000.0) ||
        !in_range(c.exit_max_avg_fast_spread_points, 0.0, 1000000.0) ||
        !in_range(c.exit_max_avg_slow_spread_points, 0.0, 1000000.0))
        return fail("gap spread limits must be 0..1000000 points");
    if (!in_range(c.fast_coef_period, 2.0, 4000.0))
        return fail("gap_fast_coef_period must be 2..4000");
    if (!in_range(c.min_fast_coef, 0.0, 1.0))
        return fail("gap_min_fast_coef must be 0..1");
    if (!in_range(c.min_gap_fast_points, 0.0, 1000000.0))
        return fail("gap_min_gap_fast_points must be 0..1000000");
    if (!in_range(c.gap_fast_ticks, 1.0, 4000.0))
        return fail("gap_fast_ticks must be 1..4000");
    if (!in_range(c.min_tps, 0.0, 100000.0) ||
        !in_range(c.tps_window_ms, 1.0, 600000.0))
        return fail("gap_min_tps 0..100000, tps_window_ms 1..600000");
    if (!in_range(c.gap_confirm_ms, 0.0, 3600000.0) ||
        !in_range(c.gap_confirm_points, 0.0, 1000000.0))
        return fail("gap confirm_ms 0..3600000, confirm_points "
                    "0..1000000");
    if (!in_range(c.slow_jump_points, 0.0, 1000000.0) ||
        !in_range(c.slow_jump_ms, 1.0, 600000.0) ||
        !in_range(c.slow_jump_cooldown_ms, 0.0, 86400000.0))
        return fail("gap slow-jump limits out of range");
    if (c.slow_jump_points > 0.0 && c.slow_jump_cooldown_ms <= 0)
        return fail("gap_slow_jump_cooldown_ms must be > 0 when "
                    "gap_slow_jump_points is set");
    if (!in_range(c.bad_data_limit, 0.0, 100.0) ||
        !in_range(c.bad_data_max_spread_points, 0.0, 1000000.0))
        return fail("gap bad-data limits out of range");
    if (!in_range(c.freeze_ms, 0.0, 86400000.0))
        return fail("gap_freeze_ms must be 0..86400000");

    out = c;
    return true;
}

} // namespace hft
