#include "hft/ui_schedule.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace hft {

namespace {

#ifdef _WIN32
std::wstring schedule_mapping_name(const wchar_t* base, const char* ns) {
    std::wstring name = base;
    if (ns != nullptr && ns[0] != '\0') {
        name += L"_";
        for (const char* p = ns; *p != '\0'; ++p)
            name.push_back(static_cast<wchar_t>(
                static_cast<unsigned char>(*p)));
    }
    return name;
}

std::uint64_t schedule_edit_now_ns() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}
#endif

std::string_view schedule_edit_trim(std::string_view s) noexcept {
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' ||
            s.front() == '\r' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' ||
            s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

int schedule_edit_digit(char c) noexcept {
    return (c >= '0' && c <= '9') ? c - '0' : -1;
}

bool schedule_edit_parse_token(std::string_view token,
                                  std::int32_t& out) noexcept {
    token = schedule_edit_trim(token);
    int year = 0;
    int month = 0;
    int day = 0;
    if (token.size() == 5) {
        if (token[2] != '-') return false;
        const int m0 = schedule_edit_digit(token[0]);
        const int m1 = schedule_edit_digit(token[1]);
        const int d0 = schedule_edit_digit(token[3]);
        const int d1 = schedule_edit_digit(token[4]);
        if (m0 < 0 || m1 < 0 || d0 < 0 || d1 < 0) return false;
        month = m0 * 10 + m1;
        day = d0 * 10 + d1;
    } else if (token.size() == 10) {
        if (token[4] != '-' || token[7] != '-') return false;
        int digits[8] = {};
        const std::size_t pos[8] = {0, 1, 2, 3, 5, 6, 8, 9};
        for (int i = 0; i < 8; ++i) {
            digits[i] = schedule_edit_digit(token[pos[i]]);
            if (digits[i] < 0) return false;
        }
        year = digits[0] * 1000 + digits[1] * 100 +
               digits[2] * 10 + digits[3];
        month = digits[4] * 10 + digits[5];
        day = digits[6] * 10 + digits[7];
    } else {
        return false;
    }
    if (!schedule_holiday_date_valid(year, month, day)) return false;
    out = year * 10000 + month * 100 + day;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// v2 profile diagnostics
// ---------------------------------------------------------------------------

#ifdef _WIN32

UiSchedulePublisherV2::UiSchedulePublisherV2(const char* ns) {
    HANDLE map = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(UiScheduleShmV2)),
        schedule_mapping_name(kUiScheduleV2Name, ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = static_cast<UiScheduleShmV2*>(base);
    if (shm_->magic != kUiScheduleV2Magic ||
        shm_->version != kUiScheduleV2Version) {
        ZeroMemory(base, sizeof(UiScheduleShmV2));
        shm_->magic = kUiScheduleV2Magic;
        shm_->version = kUiScheduleV2Version;
    } else if ((shm_->seq & 1ULL) != 0) {
        shm_->seq = 0;
    }
}

UiSchedulePublisherV2::~UiSchedulePublisherV2() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

void UiSchedulePublisherV2::publish(const UiScheduleBlobV2& blob) {
    if (shm_ == nullptr) return;
    const std::uint64_t seq = shm_->seq;
    shm_->seq = seq + 1;
    shm_->blob = blob;
    shm_->seq = seq + 2;
}

UiScheduleReaderV2::UiScheduleReaderV2(const char* ns) {
    HANDLE map = OpenFileMappingW(
        FILE_MAP_READ, FALSE,
        schedule_mapping_name(kUiScheduleV2Name, ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    auto* shm = static_cast<const UiScheduleShmV2*>(base);
    if (shm->magic != kUiScheduleV2Magic ||
        shm->version != kUiScheduleV2Version) {
        UnmapViewOfFile(base);
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = shm;
}

UiScheduleReaderV2::~UiScheduleReaderV2() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

bool UiScheduleReaderV2::read_latest(UiScheduleBlobV2& out) const {
    if (shm_ == nullptr) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::uint64_t s1 = shm_->seq;
        if ((s1 & 1) != 0) {
            Sleep(0);
            continue;
        }
        if (s1 == 0) return false;
        out = shm_->blob;
        const std::uint64_t s2 = shm_->seq;
        if (s1 == s2) return true;
        Sleep(0);
    }
    return false;
}

UiScheduleEditReader::UiScheduleEditReader(const char* ns) {
    HANDLE map = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(UiScheduleEditShm)),
        schedule_mapping_name(kUiScheduleEditName, ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = static_cast<UiScheduleEditShm*>(base);
    if (shm_->magic != kUiScheduleEditMagic ||
        shm_->version != kUiScheduleEditVersion) {
        ZeroMemory(base, sizeof(UiScheduleEditShm));
        shm_->magic = kUiScheduleEditMagic;
        shm_->version = kUiScheduleEditVersion;
    }
    read_idx_ = shm_->write_idx;
}

UiScheduleEditReader::~UiScheduleEditReader() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

bool UiScheduleEditReader::read_next(UiScheduleEditCmd& out) {
    if (shm_ == nullptr) return false;
    const std::uint64_t write = shm_->write_idx;
    if (write < read_idx_) read_idx_ = write; // writer restarted
    if (write == read_idx_) return false;
    const UiScheduleEditCmd* slot =
        &shm_->ring[read_idx_ % kUiScheduleEditCapacity];
    if (slot->seq != read_idx_) return false;
    out = *slot;
    ++read_idx_;
    return true;
}

UiScheduleEditWriter::UiScheduleEditWriter(const char* ns) {
    HANDLE map = OpenFileMappingW(
        FILE_MAP_ALL_ACCESS, FALSE,
        schedule_mapping_name(kUiScheduleEditName, ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    auto* shm = static_cast<UiScheduleEditShm*>(base);
    if (shm->magic != kUiScheduleEditMagic ||
        shm->version != kUiScheduleEditVersion) {
        UnmapViewOfFile(base);
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = shm;
}

UiScheduleEditWriter::~UiScheduleEditWriter() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

void UiScheduleEditWriter::push(UiScheduleEditCmd command) {
    if (shm_ == nullptr) return;
    const std::uint64_t idx = shm_->write_idx;
    command.seq = idx;
    if (command.ts_ns == 0) command.ts_ns = schedule_edit_now_ns();
    shm_->ring[idx % kUiScheduleEditCapacity] = command;
    std::atomic_thread_fence(std::memory_order_release);
    shm_->write_idx = idx + 1;
}

#else

UiSchedulePublisherV2::UiSchedulePublisherV2(const char*) {}
UiSchedulePublisherV2::~UiSchedulePublisherV2() {}
void UiSchedulePublisherV2::publish(const UiScheduleBlobV2&) {}

UiScheduleReaderV2::UiScheduleReaderV2(const char*) {}
UiScheduleReaderV2::~UiScheduleReaderV2() {}
bool UiScheduleReaderV2::read_latest(UiScheduleBlobV2&) const { return false; }

UiScheduleEditReader::UiScheduleEditReader(const char*) {}
UiScheduleEditReader::~UiScheduleEditReader() {}
bool UiScheduleEditReader::read_next(UiScheduleEditCmd&) { return false; }

UiScheduleEditWriter::UiScheduleEditWriter(const char*) {}
UiScheduleEditWriter::~UiScheduleEditWriter() {}
void UiScheduleEditWriter::push(UiScheduleEditCmd) {}

#endif

std::uint32_t ui_schedule_holiday_text_parse(
    std::string_view text, std::int32_t* out,
    std::uint32_t capacity) noexcept {
    if (out == nullptr || capacity == 0) return 0;
    std::uint32_t count = 0;
    std::string_view rest = schedule_edit_trim(text);
    while (!rest.empty()) {
        const std::size_t sep = rest.find_first_of(",; ");
        const std::string_view token =
            sep == std::string_view::npos ? rest : rest.substr(0, sep);
        if (!token.empty()) {
            std::int32_t encoded = 0;
            if (!schedule_edit_parse_token(token, encoded))
                return capacity + 1;
            bool duplicate = false;
            for (std::uint32_t i = 0; i < count; ++i)
                if (out[i] == encoded) duplicate = true;
            if (!duplicate) {
                if (count >= capacity) return capacity + 1;
                out[count++] = encoded;
            }
        }
        if (sep == std::string_view::npos) break;
        rest.remove_prefix(sep + 1);
    }
    return count;
}

std::string ui_schedule_holiday_text_format(
    const std::int32_t* days, std::uint32_t count) {
    std::string out;
    if (days == nullptr) return out;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::int32_t value = days[i];
        if (value <= 0) continue;
        char item[20];
        if (value >= 10000) {
            std::snprintf(item, sizeof(item), "%04d-%02d-%02d",
                          value / 10000, (value / 100) % 100,
                          value % 100);
        } else {
            std::snprintf(item, sizeof(item), "%02d-%02d",
                          value / 100, value % 100);
        }
        if (!out.empty()) out += ';';
        out += item;
    }
    return out;
}

} // namespace hft
