#pragma once
// S24: per-FIX-session message/event log (messages.current.log +
// event.current.log). Plain text, one append-only pair per session prefix.
// Outbound/inbound frames are logged with SOH rendered as '|'; fields 554
// (Password) and 925 (NewPassword) are ALWAYS redacted, so the logs can be
// shared without leaking credentials. The engine never logs the env DPAPI
// password elsewhere either.
#include "types.hpp"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace hft {

class FixLog {
public:
    void open(const std::string& prefix) {
        if (prefix.empty()) return;
        prefix_ = prefix;
        const std::filesystem::path dir =
            std::filesystem::path(prefix).parent_path();
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
        }
        messages_.open(prefix + ".messages.current.log",
                       std::ios::out | std::ios::app);
        events_.open(prefix + ".event.current.log",
                     std::ios::out | std::ios::app);
        enabled_ = messages_.is_open() || events_.is_open();
        event(enabled_ ? "log opened" : "log open FAILED");
    }

    bool enabled() const noexcept { return enabled_; }
    const std::string& prefix() const noexcept { return prefix_; }

    void event(const std::string& text) {
        if (!events_.is_open()) return;
        std::lock_guard<std::mutex> lock(mu_);
        events_ << now_ns() << " EVENT " << text << '\n';
        events_.flush();
    }

    void message(const char* direction, const std::string& frame, Nanos ts) {
        if (!messages_.is_open()) return;
        std::string clean = frame;
        redact(clean);
        for (char& c : clean)
            if (c == '\x01') c = '|';
        std::lock_guard<std::mutex> lock(mu_);
        messages_ << ts << ' ' << direction << ' ' << clean << '\n';
        messages_.flush();
    }

private:
    static void redact_field(std::string& s, const char* tag) {
        const std::string needle = std::string(1, '\x01') + tag;
        std::size_t pos = 0;
        while ((pos = s.find(needle, pos)) != std::string::npos) {
            const std::size_t value = pos + needle.size();
            std::size_t end = s.find('\x01', value);
            if (end == std::string::npos) end = s.size();
            s.replace(value, end - value, "***");
            pos = value + 3;
        }
    }

    static void redact(std::string& frame) {
        redact_field(frame, "554=");
        redact_field(frame, "925=");
    }

    std::string   prefix_;
    std::ofstream messages_;
    std::ofstream events_;
    std::mutex    mu_;
    bool          enabled_ = false;
};

} // namespace hft
