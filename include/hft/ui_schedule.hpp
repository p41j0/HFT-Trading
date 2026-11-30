#pragma once
// UI schedule bridge v1: optional diagnostics mapping, separate from the
// frozen UiSnapshot v2 and UiMeta v1 mappings. The engine publishes the
// entry-gate schedule; the UI only reads it. Absence of this mapping is safe
// and means "schedule diagnostics unavailable", never "entries open".

#include "hft/trading_schedule.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <cstdint>

namespace hft {

constexpr std::uint32_t kUiScheduleMagic = 0x55534331u; // "USC1"
constexpr std::uint32_t kUiScheduleVersion = 1;
constexpr const wchar_t* kUiScheduleName = L"hft_ui_schedule_v1";

struct UiScheduleBlob {
    std::uint64_t ts_ns = 0;
    std::int32_t  enabled = 0;
    std::int32_t  state = 0; // ScheduleState
    std::int64_t  next_change_ns = 0;
    std::int32_t  start_min = 0;
    std::int32_t  end_min = 0;
    std::uint32_t days_mask = 0;
    std::uint32_t news_count = 0;
    NewsWindow    news[ScheduleConfig::kMaxNews]{};
};

struct UiScheduleShm {
    std::uint32_t magic = kUiScheduleMagic;
    std::uint32_t version = kUiScheduleVersion;
    std::uint64_t seq = 0;
    UiScheduleBlob blob{};
};

class UiSchedulePublisher {
public:
    explicit UiSchedulePublisher(const char* ns = nullptr);
    ~UiSchedulePublisher();

    UiSchedulePublisher(const UiSchedulePublisher&) = delete;
    UiSchedulePublisher& operator=(const UiSchedulePublisher&) = delete;

    bool valid() const { return shm_ != nullptr; }
    void publish(const UiScheduleBlob& blob);

private:
    void* mapping_ = nullptr;
    UiScheduleShm* shm_ = nullptr;
};

class UiScheduleReader {
public:
    explicit UiScheduleReader(const char* ns = nullptr);
    ~UiScheduleReader();

    UiScheduleReader(const UiScheduleReader&) = delete;
    UiScheduleReader& operator=(const UiScheduleReader&) = delete;

    bool valid() const { return shm_ != nullptr; }
    bool read_latest(UiScheduleBlob& out) const;

private:
    void* mapping_ = nullptr;
    const UiScheduleShm* shm_ = nullptr;
};

// ---------------------------------------------------------------------------
// S22: additive profile diagnostics and live edit sidecar. These are separate
// mappings, so the frozen UI bridge v2 / meta v1 layouts are untouched, and
// hft_ui_schedule_v1 keeps its S20 meaning (global gate).
// ---------------------------------------------------------------------------

constexpr std::uint32_t kUiScheduleV2Magic = 0x55534332u; // "USC2"
constexpr std::uint32_t kUiScheduleV2Version = 1;
constexpr const wchar_t* kUiScheduleV2Name = L"hft_ui_schedule_v2";
constexpr std::size_t   kUiScheduleMaxProfiles = kScheduleMaxProfiles;
constexpr std::size_t   kUiScheduleProfileNameLen = 16;
constexpr std::size_t   kUiScheduleHolidayCap =
    kScheduleMaxHolidays;

struct UiScheduleProfileV2 {
    char           name[kUiScheduleProfileNameLen] = {};
    std::int32_t enabled = 0;
    std::int32_t zone = 0; // ScheduleZone
    std::int32_t state = 0; // ScheduleState
    std::int32_t start_min = 0;
    std::int32_t end_min = 0;
    std::uint32_t days_mask = 0;
    std::int32_t close_all = 0;
    std::uint32_t holiday_count = 0;
    std::int32_t  holidays[kUiScheduleHolidayCap]{}; // 0/YYYYMMDD
    std::int64_t  next_change_ns = 0;
    std::int32_t  instance_count = 0;
    std::int32_t  reserved = 0;
};

struct UiScheduleBlobV2 {
    std::uint64_t ts_ns = 0;
    std::int32_t  profile_count = 0;
    std::int32_t  instance_count = 0;
    std::uint32_t reserved = 0;
    UiScheduleProfileV2 profiles[kUiScheduleMaxProfiles]{};
};

struct UiScheduleShmV2 {
    std::uint32_t magic = kUiScheduleV2Magic;
    std::uint32_t version = kUiScheduleV2Version;
    std::uint64_t seq = 0;
    UiScheduleBlobV2 blob{};
};

class UiSchedulePublisherV2 {
public:
    explicit UiSchedulePublisherV2(const char* ns = nullptr);
    ~UiSchedulePublisherV2();
    UiSchedulePublisherV2(const UiSchedulePublisherV2&) = delete;
    UiSchedulePublisherV2& operator=(const UiSchedulePublisherV2&) = delete;

    bool valid() const { return shm_ != nullptr; }
    void publish(const UiScheduleBlobV2& blob);

private:
    void* mapping_ = nullptr;
    UiScheduleShmV2* shm_ = nullptr;
};

class UiScheduleReaderV2 {
public:
    explicit UiScheduleReaderV2(const char* ns = nullptr);
    ~UiScheduleReaderV2();
    UiScheduleReaderV2(const UiScheduleReaderV2&) = delete;
    UiScheduleReaderV2& operator=(const UiScheduleReaderV2&) = delete;

    bool valid() const { return shm_ != nullptr; }
    bool read_latest(UiScheduleBlobV2& out) const;

private:
    void* mapping_ = nullptr;
    const UiScheduleShmV2* shm_ = nullptr;
};

// UI -> engine live editor. The engine creates the mapping; the UI opens it
// and appends commands. A command is a complete small value (no pointers).
constexpr std::uint32_t kUiScheduleEditMagic = 0x55534531u; // "USE1"
constexpr std::uint32_t kUiScheduleEditVersion = 1;
constexpr const wchar_t* kUiScheduleEditName = L"hft_ui_schedule_edit_v1";
constexpr std::size_t   kUiScheduleEditCapacity = 64;

enum UiScheduleEditKind : std::uint32_t {
    UiScheduleEditNone = 0,
    UiScheduleEditApplyProfile = 1,
    UiScheduleEditAssignInstance = 2,
};

struct UiScheduleEditCmd {
    std::uint64_t seq = 0; // writer slot generation = ring index
    std::uint64_t ts_ns = 0;
    std::uint32_t kind = 0;
    std::int32_t enabled = 0;
    std::int32_t start_min = -1;
    std::int32_t end_min = -1;
    std::uint32_t days_mask = 0;
    std::int32_t zone = 0;
    std::int32_t close_all = 0;
    std::uint32_t holiday_count = 0;
    std::int32_t  holidays[kUiScheduleHolidayCap]{};
    char profile[kUiScheduleProfileNameLen] = {};
    char instance[48] = {};
};

struct UiScheduleEditShm {
    std::uint32_t magic = kUiScheduleEditMagic;
    std::uint32_t version = kUiScheduleEditVersion;
    std::uint64_t write_idx = 0;
    UiScheduleEditCmd ring[kUiScheduleEditCapacity]{};
};

class UiScheduleEditReader {
public:
    explicit UiScheduleEditReader(const char* ns = nullptr);
    ~UiScheduleEditReader();
    UiScheduleEditReader(const UiScheduleEditReader&) = delete;
    UiScheduleEditReader& operator=(const UiScheduleEditReader&) = delete;

    bool valid() const { return shm_ != nullptr; }
    bool read_next(UiScheduleEditCmd& out);

private:
    void* mapping_ = nullptr;
    UiScheduleEditShm* shm_ = nullptr;
    std::uint64_t read_idx_ = 0;
};

class UiScheduleEditWriter {
public:
    explicit UiScheduleEditWriter(const char* ns = nullptr);
    ~UiScheduleEditWriter();
    UiScheduleEditWriter(const UiScheduleEditWriter&) = delete;
    UiScheduleEditWriter& operator=(const UiScheduleEditWriter&) = delete;

    bool valid() const { return shm_ != nullptr; }
    void push(UiScheduleEditCmd command);

private:
    void* mapping_ = nullptr;
    UiScheduleEditShm* shm_ = nullptr;
};

// Editor text helpers: "YYYY-MM-DD;MM-DD" <-> encoded 0/YYYYMMDD values.
std::uint32_t ui_schedule_holiday_text_parse(
    std::string_view text, std::int32_t* out,
    std::uint32_t capacity) noexcept;
std::string ui_schedule_holiday_text_format(
    const std::int32_t* days, std::uint32_t count);

} // namespace hft
