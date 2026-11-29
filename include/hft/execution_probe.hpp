#pragma once
// S5 Execution Control: external-provider probe (WP7 "External Provider").
//
// In own-trades mode the engine observes its own fills. In external mode a
// separate account is the canary: every Period seconds this controller sends
// a real minimum-lot Buy market order and immediately closes it. The SLOWER
// of the two execution times (open, close) is compared with the threshold.
// Slow -> entries are blocked; a later fast probe lifts the block by itself.
// The total/consecutive counters of own-trades mode are not used here.
//
// Safety rules for a real-money test account:
//   * one probe in flight at a time, never overlapping a slow period;
//   * the close uses the exact position ticket and filled volume;
//   * a rejected close is retried a bounded number of times;
//   * losing the EA link while an open is unconfirmed, or while a close stays
//     unconfirmed, latches Ambiguous and blocks entries until restart. We
//     never guess a ticket or open a second test position to "fix" state;
//   * probe orders never enter the strategy PositionKeeper/risk/journal path.
//
// The class is a deterministic state machine: step() receives the clock and
// an IOrderVenue, so unit tests can drive it with a fake venue and no sockets.
#include "execution.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace hft {

struct ExecutionProbeConfig {
    bool          enabled      = false;
    char          symbol[12]   = {};
    Lots          lots         = 0;
    std::uint32_t magic        = 0;
    char          comment[32]  = "HFT_PROBE";
    Nanos         threshold_ns = 0;
    Nanos         period_ns    = 0;
    Nanos         timeout_ns   = 0;
    std::uint32_t max_close_attempts = 3;
    bool          log_events   = true;

    bool validate(std::string* error = nullptr) const {
        const auto fail = [&](const char* message) {
            if (error != nullptr) *error = message;
            return false;
        };
        if (!enabled)
            return true;
        if (symbol[0] == '\0')
            return fail("probe symbol is empty");
        if (lots <= 0)
            return fail("probe lots must be > 0");
        if (threshold_ns <= 0 || period_ns <= 0 || timeout_ns <= 0)
            return fail("probe timing must be > 0");
        if (timeout_ns < threshold_ns)
            return fail("probe timeout must be >= threshold");
        if (timeout_ns > period_ns)
            return fail("probe timeout must be <= period");
        if (max_close_attempts == 0 || max_close_attempts > 10)
            return fail("probe max_close_attempts must be 1..10");
        return true;
    }
};

enum class ExecutionProbeState : std::uint8_t {
    Idle = 0,
    Opening,
    Closing,
    Ambiguous
};

inline const char* execution_probe_state_name(
    ExecutionProbeState state) noexcept {
    switch (state) {
        case ExecutionProbeState::Idle: return "IDLE";
        case ExecutionProbeState::Opening: return "OPENING";
        case ExecutionProbeState::Closing: return "CLOSING";
        case ExecutionProbeState::Ambiguous: return "AMBIGUOUS";
    }
    return "?";
}

class ExecutionProbe final {
public:
    ExecutionProbe() = default;
    explicit ExecutionProbe(const ExecutionProbeConfig& config) {
        configure(config);
    }

    void configure(const ExecutionProbeConfig& config) noexcept {
        config_ = config;
        reset();
    }

    void reset() noexcept {
        state_           = ExecutionProbeState::Idle;
        connected_       = false;
        completed_       = false;
        blocked_         = false;
        ambiguous_       = false;
        next_due_ns_     = 0;
        open_sent_ns_    = 0;
        close_sent_ns_   = 0;
        deadline_ns_     = 0;
        retry_at_ns_     = 0;
        open_id_         = 0;
        close_id_        = 0;
        ticket_          = 0;
        close_lots_      = 0;
        open_ms_         = 0.0;
        close_ms_        = 0.0;
        runs_            = 0;
        slow_runs_       = 0;
        failures_        = 0;
        close_attempts_  = 0;
    }

    // Call from the trading loop even without a market tick: venue reports
    // are what complete a probe.
    void step(Nanos now, IOrderVenue& venue, bool connected) {
        if (!config_.enabled) return;

        if (connected_ && !connected) {
            completed_ = false;
            // The open was sent but its ticket never came back. The test
            // account may hold an untracked position: fail closed, no guessing.
            if (state_ == ExecutionProbeState::Opening) {
                ++failures_;
                become_ambiguous("open report lost with the EA link");
            } else if (config_.log_events) {
                std::printf("PROBE [%s] EA link lost in state %s\n",
                            config_.symbol,
                            execution_probe_state_name(state_));
            }
        } else if (!connected_ && connected) {
            completed_    = false;
            next_due_ns_  = now; // re-prove immediately after reattach
        }
        connected_ = connected;

        while (auto report = venue.poll_report()) {
            if (state_ == ExecutionProbeState::Ambiguous) continue;
            handle_report(*report, now, venue);
        }
        if (!connected_ || state_ == ExecutionProbeState::Ambiguous)
            return;

        if (state_ == ExecutionProbeState::Idle) {
            if (now < next_due_ns_) return;
            send_open(now, venue);
            return;
        }
        if (state_ == ExecutionProbeState::Opening) {
            if (now > deadline_ns_) {
                ++failures_;
                become_ambiguous("open report timeout");
            }
            return;
        }
        // Closing: a rejection schedules a short retry; silence past the
        // deadline resends the same close (idempotent by position ticket) or
        // latches Ambiguous once the bounded attempts are exhausted.
        if (retry_at_ns_ != 0 && now >= retry_at_ns_) {
            send_close(now, venue);
            return;
        }
        if (now > deadline_ns_) {
            if (close_attempts_ >= config_.max_close_attempts) {
                ++failures_;
                become_ambiguous("close report timeout");
            } else {
                send_close(now, venue);
            }
        }
    }

    bool enabled() const noexcept { return config_.enabled; }
    bool ready() const noexcept {
        return !config_.enabled ||
               (connected_ && completed_ && !ambiguous_);
    }
    bool blocked() const noexcept {
        return config_.enabled && (blocked_ || ambiguous_);
    }
    bool ambiguous() const noexcept { return ambiguous_; }
    bool in_flight() const noexcept {
        return state_ == ExecutionProbeState::Opening ||
               state_ == ExecutionProbeState::Closing;
    }
    ExecutionProbeState state() const noexcept { return state_; }
    double last_open_ms() const noexcept { return open_ms_; }
    double last_close_ms() const noexcept { return close_ms_; }
    std::uint64_t runs() const noexcept { return runs_; }
    std::uint64_t slow_runs() const noexcept { return slow_runs_; }
    std::uint64_t failures() const noexcept { return failures_; }
    std::uint32_t close_attempts() const noexcept {
        return close_attempts_;
    }
    std::uint64_t ticket() const noexcept { return ticket_; }

private:
    static bool status_is(const ExecutionReport& report,
                          const char* value) {
        return std::strcmp(report.status, value) == 0;
    }

    double report_ms(const ExecutionReport& report, Nanos now,
                     Nanos sent_ns) const noexcept {
        const Nanos latency = report.latency_ns > 0
                                  ? report.latency_ns
                                  : (now > sent_ns ? now - sent_ns : 0);
        return static_cast<double>(latency) / 1e6;
    }

    void send_open(Nanos now, IOrderVenue& venue) {
        OrderRequest request{};
        std::snprintf(request.symbol, sizeof(request.symbol), "%s",
                      config_.symbol);
        request.side       = Side::Buy;
        request.qty        = config_.lots;
        request.type       = OrderType::Market;
        request.tif        = TimeInForce::IOC;
        request.created_ns = now;
        request.magic      = config_.magic;
        request.policy_set = true;
        std::snprintf(request.comment, sizeof(request.comment), "%s",
                      config_.comment);
        open_id_        = venue.send_order(request);
        open_sent_ns_   = now;
        deadline_ns_    = now + config_.timeout_ns;
        retry_at_ns_    = 0;
        close_attempts_ = 0;
        state_          = ExecutionProbeState::Opening;
        if (config_.log_events)
            std::printf("PROBE [%s] open BUY %s id=%llu (test account)\n",
                        config_.symbol,
                        lots_to_string(config_.lots).c_str(),
                        static_cast<unsigned long long>(open_id_));
    }

    void send_close(Nanos now, IOrderVenue& venue) {
        OrderRequest request{};
        std::snprintf(request.symbol, sizeof(request.symbol), "%s",
                      config_.symbol);
        request.side        = Side::Sell;
        request.qty         = close_lots_;
        request.type        = OrderType::Market;
        request.tif         = TimeInForce::IOC;
        request.created_ns  = now;
        request.magic       = config_.magic;
        request.policy_set  = true;
        request.position_id = ticket_;
        std::snprintf(request.comment, sizeof(request.comment), "%s",
                      config_.comment);
        close_id_        = venue.send_order(request);
        close_sent_ns_   = now;
        deadline_ns_     = now + config_.timeout_ns;
        retry_at_ns_     = 0;
        ++close_attempts_;
        state_           = ExecutionProbeState::Closing;
        if (config_.log_events)
            std::printf("PROBE [%s] close ticket=%llu %s id=%llu\n",
                        config_.symbol,
                        static_cast<unsigned long long>(ticket_),
                        lots_to_string(close_lots_).c_str(),
                        static_cast<unsigned long long>(close_id_));
    }

    void handle_report(const ExecutionReport& report, Nanos now,
                       IOrderVenue& venue) {
        if (state_ == ExecutionProbeState::Opening &&
            report.client_order_id == open_id_) {
            if (status_is(report, "REJECTED") ||
                status_is(report, "CANCELLED")) {
                ++failures_;
                blocked_     = true;
                completed_   = true;
                state_       = ExecutionProbeState::Idle;
                next_due_ns_ = now + config_.period_ns;
                if (config_.log_events)
                    std::printf("PROBE [%s] open REJECTED - entries blocked "
                                "(no test position)\n", config_.symbol);
                return;
            }
            if (!status_is(report, "FILLED")) return;
            open_ms_   = report_ms(report, now, open_sent_ns_);
            ticket_    = report.position_id;
            close_lots_ = report.filled_qty > 0 ? report.filled_qty
                                                : config_.lots;
            if (ticket_ == 0) {
                ++failures_;
                become_ambiguous("open filled without a position ticket");
                return;
            }
            send_close(now, venue);
            return;
        }

        if (state_ != ExecutionProbeState::Closing ||
            report.client_order_id != close_id_)
            return;

        if (status_is(report, "REJECTED") ||
            status_is(report, "CANCELLED")) {
            ++failures_;
            blocked_ = true;
            if (close_attempts_ >= config_.max_close_attempts) {
                become_ambiguous("close rejected - test position may remain");
            } else {
                retry_at_ns_ = now + 250000000LL;
                if (config_.log_events)
                    std::printf("PROBE [%s] close REJECTED - retry %u/%u\n",
                                config_.symbol,
                                static_cast<unsigned>(
                                    close_attempts_ + 1),
                                static_cast<unsigned>(
                                    config_.max_close_attempts));
            }
            return;
        }
        if (!status_is(report, "FILLED")) return;

        close_ms_ = report_ms(report, now, close_sent_ns_);
        ++runs_;
        const double slower_ms =
            open_ms_ > close_ms_ ? open_ms_ : close_ms_;
        const double threshold_ms =
            static_cast<double>(config_.threshold_ns) / 1e6;
        const bool slow           = slower_ms >= threshold_ms;
        const bool was_blocked    = blocked_;
        if (slow) ++slow_runs_;
        blocked_     = slow;
        completed_   = true;
        state_       = ExecutionProbeState::Idle;
        next_due_ns_ = now + config_.period_ns;
        if (config_.log_events) {
            std::printf("PROBE [%s] open=%.1fms close=%.1fms "
                        "slower=%.1fms limit=%.1fms %s\n",
                        config_.symbol, open_ms_, close_ms_, slower_ms,
                        threshold_ms,
                        slow ? "SLOW - entries blocked"
                             : "FAST - entries allowed");
            if (!slow && was_blocked)
                std::printf("PROBE [%s] recovered - entries resumed\n",
                            config_.symbol);
        }
    }

    void become_ambiguous(const char* reason) {
        ambiguous_   = true;
        blocked_     = true;
        completed_   = false;
        state_       = ExecutionProbeState::Ambiguous;
        deadline_ns_ = 0;
        retry_at_ns_ = 0;
        if (config_.log_events)
            std::printf("PROBE [%s] CRITICAL %s - restart required, "
                        "check the test account\n",
                        config_.symbol, reason);
    }

    ExecutionProbeConfig config_{};
    ExecutionProbeState state_ = ExecutionProbeState::Idle;
    bool connected_ = false;
    bool completed_ = false;
    bool blocked_   = false;
    bool ambiguous_ = false;
    Nanos next_due_ns_   = 0;
    Nanos open_sent_ns_  = 0;
    Nanos close_sent_ns_ = 0;
    Nanos deadline_ns_   = 0;
    Nanos retry_at_ns_   = 0;
    std::uint64_t open_id_   = 0;
    std::uint64_t close_id_  = 0;
    std::uint64_t ticket_    = 0;
    Lots close_lots_         = 0;
    double open_ms_          = 0.0;
    double close_ms_         = 0.0;
    std::uint64_t runs_      = 0;
    std::uint64_t slow_runs_ = 0;
    std::uint64_t failures_  = 0;
    std::uint32_t close_attempts_ = 0;
};

} // namespace hft
