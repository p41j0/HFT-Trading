#pragma once
// UI schedule bridge v1: optional diagnostics mapping, separate from the
// frozen UiSnapshot v2 and UiMeta v1 mappings. The engine publishes the
// entry-gate schedule; the UI only reads it. Absence of this mapping is safe
// and means "schedule diagnostics unavailable", never "entries open".

#include "hft/trading_schedule.hpp"

#include <cstddef>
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

} // namespace hft
