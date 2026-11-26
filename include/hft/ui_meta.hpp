#pragma once
// UI metadata bridge v1 (separate named mapping from hft_ui_bridge_v2).
//
// The v2 snapshot layout is frozen: the running live engine and desktop UI
// consume it. Diagnostics missing from v2 (build identity, environment,
// account, per-engine feed freshness, guard state, remaining risk spacing)
// live here instead.
//
// A new engine publishes this mapping next to v2. A new UI opens it
// optionally: if it is absent (old engine) the UI keeps working with v2 and
// labels the missing diagnostics as "legacy engine", never as zeros.
//
// Seqlock discipline is the same as v2: odd seq = writer mid-update; the
// reader retries a torn read. Single writer (engine), multiple readers.

#include <cstdint>
#include <cstddef>

namespace hft {

constexpr std::uint32_t kUiMetaMagic = 0x55494D31u; // "UIM1"
constexpr std::uint32_t kUiMetaVersion = 1;
constexpr std::size_t   kUiMetaMaxEngines = 8;
constexpr const wchar_t* kUiMetaName = L"hft_ui_meta_v1";

enum UiFeedRole : std::int32_t {
    UiFeed_Fast = 0,
    UiFeed_Slow = 1,
    UiFeed_Signal = 2,
};

struct UiFeedMeta {
    char              source[24] = {}; // venue / connector label
    std::int32_t      role = UiFeed_Fast;
    std::int32_t      connected = 0;
    std::int32_t      subscribed = 0;
    std::int32_t      price_digits = 0;
    std::int64_t      last_tick_ns = 0; // absolute ns; 0 = never
    std::int64_t      bid_px = 0;       // fixed-point Px
    std::int64_t      ask_px = 0;       // fixed-point Px
    std::int32_t      spread_pts = 0;
    std::int32_t      tps_x10 = 0;       // ticks/second * 10
};

struct UiEngineMeta {
    char              name[16] = {};
    char              symbol[16] = {};
    char              strategy[16] = {};
    std::int32_t      kind = 0; // UiProcKind
    std::int32_t      stopped = 0;
    std::int32_t      entries_paused = 0;
    std::int32_t      open_positions = 0;
    std::int32_t      exec_blocked = 0;
    std::int32_t      slip_blocked = 0;
    std::int32_t      exec_total = 0;
    std::int32_t      exec_consec = 0;
    std::int32_t      slip_total = 0;
    std::int32_t      slip_consec = 0;
    std::int64_t      net_lots = 0; // signed micro-lots
    std::int64_t      realized_cents = 0;
    std::uint64_t     orders = 0;
    std::uint64_t     fills = 0;
    std::uint64_t     closes = 0;
    std::uint64_t     signals = 0;
    std::int32_t      gap_x100 = 0;          // strategy metric * 100
    std::int32_t      spacing_remain_ms = 0; // risk order spacing
    UiFeedMeta        fast{};
    UiFeedMeta        slow{};
};

struct UiMetaBlob {
    std::uint64_t     ts_ns = 0; // publisher clock (ns)
    std::uint32_t     engine_count = 0;
    std::uint32_t     pid = 0;
    std::int32_t      ready = 0;
    std::int32_t      entries_enabled = 0;
    std::int32_t      entries_paused = 0;
    std::int32_t      clock_offset_ms = 0;
    std::int32_t      clock_breached = 0;
    std::int32_t      stale_ms = 0;
    std::int64_t      point_px = 0;
    char              build[24] = {};
    char              mode[16] = {};
    char              env[8] = {};
    char              account[32] = {};
    char              host[64] = {};
    UiEngineMeta      engines[kUiMetaMaxEngines];
};

struct UiMetaShm {
    std::uint32_t magic = kUiMetaMagic;
    std::uint32_t version = kUiMetaVersion;
    std::uint64_t seq = 0;
    UiMetaBlob    blob{};
};

class UiMetaPublisher {
public:
    explicit UiMetaPublisher(const char* ns = nullptr);
    ~UiMetaPublisher();
    UiMetaPublisher(const UiMetaPublisher&) = delete;
    UiMetaPublisher& operator=(const UiMetaPublisher&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    void publish(const UiMetaBlob& blob); // seqlock write

private:
    void*      mapping_ = nullptr;
    UiMetaShm* shm_ = nullptr;
};

class UiMetaReader {
public:
    explicit UiMetaReader(const char* ns = nullptr);
    ~UiMetaReader();
    UiMetaReader(const UiMetaReader&) = delete;
    UiMetaReader& operator=(const UiMetaReader&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    bool read_latest(UiMetaBlob& out) const;

private:
    void*      mapping_ = nullptr;
    UiMetaShm* shm_ = nullptr;
};

} // namespace hft
