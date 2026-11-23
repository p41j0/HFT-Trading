#pragma once
// TickWriter — binary append-only tick log (self-contained persistence; the
// format imports cleanly into ClickHouse / kdb+ via the schema below).
//
// File layout:
//   header : "TFW1" magic + u32 version(1) + u64 session start ns
//   record : fixed 64-byte TickRecord
//       u64 receive_ns, u64 exchange_ns, u32 venue_id, char symbol[12],
//       i64 bid (Px 1e-8), i64 ask (Px 1e-8), f64 bid_size, f64 ask_size
// stdio buffering (1 MiB) keeps writes off the hot path; flush every 1000
// records and at close. Enable via config "persist_ticks": true (default
// off), file under "ticks/" unless "ticks_dir" overrides.
#include "tick_crypto.hpp"
#include "types.hpp"

#include <cstdio>
#include <cstdint>
#include <string>

namespace hft {

struct TickRecord {
    std::uint64_t receive_ns;
    std::uint64_t exchange_ns;
    std::uint32_t venue_id;
    char          symbol[12];
    std::int64_t  bid;
    std::int64_t  ask;
    double        bid_size;
    double        ask_size;
};
static_assert(sizeof(TickRecord) == 64, "tick record must stay 64 bytes");

class TickWriter {
public:
    // opens <dir>/<name>.tfx (auto-named per session when empty)
    explicit TickWriter(const std::string& dir = "ticks",
                        const std::string& name = "",
                        bool encrypt = false,
                        const std::string& key_path = "state/ticks.key");
    ~TickWriter();

    bool ok() const noexcept { return file_ != nullptr; }
    const std::string& path() const noexcept { return path_; }
    std::uint64_t written() const noexcept { return written_; }

    void write(const TickData& t);
    void flush();

private:
    std::FILE*    file_    = nullptr;
    std::string   path_;
    bool          encrypt_ = false;
    TickKey       key_{};
    std::uint8_t  iv_[16] = {};
    std::uint64_t seq_    = 0;
    std::uint64_t written_     = 0;
    std::uint64_t since_flush_ = 0;
};

} // namespace hft
