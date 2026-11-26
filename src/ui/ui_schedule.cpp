#include "hft/ui_schedule.hpp"

#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace hft {

namespace {
std::wstring schedule_name(const char* ns) {
    std::wstring n = kUiScheduleName;
    if (ns != nullptr && ns[0] != '\0') {
        n += L"_";
        for (const char* p = ns; *p != '\0'; ++p)
            n.push_back(static_cast<wchar_t>(
                static_cast<unsigned char>(*p)));
    }
    return n;
}
} // namespace

#ifdef _WIN32

UiSchedulePublisher::UiSchedulePublisher(const char* ns) {
    HANDLE map = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(UiScheduleShm)), schedule_name(ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = static_cast<UiScheduleShm*>(base);
    if (shm_->magic != kUiScheduleMagic ||
        shm_->version != kUiScheduleVersion) {
        ZeroMemory(base, sizeof(UiScheduleShm));
        shm_->magic = kUiScheduleMagic;
        shm_->version = kUiScheduleVersion;
    } else if ((shm_->seq & 1ULL) != 0) {
        shm_->seq = 0;
    }
}

UiSchedulePublisher::~UiSchedulePublisher() {
}

void UiSchedulePublisher::publish(const UiScheduleBlob& blob) {
    if (shm_ == nullptr) return;
    const std::uint64_t seq = shm_->seq;
    shm_->seq = seq + 1; // odd: writer mid-update
    shm_->blob = blob;
    shm_->seq = seq + 2; // even: stable
}

UiScheduleReader::UiScheduleReader(const char* ns) {
    HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE,
                                  schedule_name(ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    auto* shm = static_cast<const UiScheduleShm*>(base);
    if (shm->magic != kUiScheduleMagic || shm->version != kUiScheduleVersion) {
        UnmapViewOfFile(base);
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = shm;
}

UiScheduleReader::~UiScheduleReader() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

bool UiScheduleReader::read_latest(UiScheduleBlob& out) const {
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

#else

UiSchedulePublisher::UiSchedulePublisher(const char*) {}
UiSchedulePublisher::~UiSchedulePublisher() {}
void UiSchedulePublisher::publish(const UiScheduleBlob&) {}

UiScheduleReader::UiScheduleReader(const char*) {}
UiScheduleReader::~UiScheduleReader() {}
bool UiScheduleReader::read_latest(UiScheduleBlob&) const { return false; }

#endif

} // namespace hft
