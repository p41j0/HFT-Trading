#include "hft/ui_symbols.hpp"

#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace hft {

namespace {

#ifdef _WIN32
std::wstring symbols_mapping_name(const wchar_t* base, const char* ns) {
    std::wstring name = base;
    if (ns != nullptr && ns[0] != '\0') {
        name += L"_";
        for (const char* p = ns; *p != '\0'; ++p)
            name.push_back(static_cast<wchar_t>(
                static_cast<unsigned char>(*p)));
    }
    return name;
}
#endif

} // namespace

bool ui_symbol_venue_has(const UiSymbolVenue& venue,
                         const char* name) noexcept {
    if (name == nullptr || name[0] == '\0') return false;
    if (venue.complete == 0) return false;
    const int count = venue.count > 0 ? venue.count : 0;
    for (int i = 0; i < count; ++i) {
        if (std::strncmp(venue.names[i], name, kUiSymbolNameLen) == 0)
            return true;
    }
    return false;
}

const UiSymbolVenue* ui_symbols_find_venue(const UiSymbolsBlob& blob,
                                           std::uint32_t venue_id) noexcept {
    for (std::uint32_t i = 0; i < blob.venue_count && i < kUiSymbolVenues; ++i) {
        if (blob.venues[i].venue_id == venue_id) return &blob.venues[i];
    }
    return nullptr;
}

#ifdef _WIN32

UiSymbolsPublisher::UiSymbolsPublisher(const char* ns) {
    HANDLE map = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(UiSymbolsShm)),
        symbols_mapping_name(kUiSymbolsName, ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = static_cast<UiSymbolsShm*>(base);
    ZeroMemory(base, sizeof(UiSymbolsShm));
    shm_->magic = kUiSymbolsMagic;
    shm_->version = kUiSymbolsVersion;
}

UiSymbolsPublisher::~UiSymbolsPublisher() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

void UiSymbolsPublisher::publish(const UiSymbolsBlob& blob) {
    if (shm_ == nullptr) return;
    const std::uint64_t seq = shm_->seq;
    shm_->seq = seq + 1;          // odd: writer mid-update
    shm_->blob = blob;
    shm_->seq = seq + 2;
}

UiSymbolsReader::UiSymbolsReader(const char* ns) {
    HANDLE map = OpenFileMappingW(
        FILE_MAP_READ, FALSE,
        symbols_mapping_name(kUiSymbolsName, ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    auto* shm = static_cast<const UiSymbolsShm*>(base);
    if (shm->magic != kUiSymbolsMagic || shm->version != kUiSymbolsVersion) {
        UnmapViewOfFile(base);
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = shm;
}

UiSymbolsReader::~UiSymbolsReader() {
    if (shm_ != nullptr) UnmapViewOfFile(const_cast<UiSymbolsShm*>(shm_));
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

bool UiSymbolsReader::read_latest(UiSymbolsBlob& out) const {
    if (shm_ == nullptr) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::uint64_t s1 = shm_->seq;
        if ((s1 & 1ULL) != 0) {
            Sleep(0);
            continue;
        }
        out = shm_->blob;
        const std::uint64_t s2 = shm_->seq;
        if (s1 == s2) return true;
        Sleep(0);
    }
    return false;
}

#else

UiSymbolsPublisher::UiSymbolsPublisher(const char*) {}
UiSymbolsPublisher::~UiSymbolsPublisher() {}
void UiSymbolsPublisher::publish(const UiSymbolsBlob&) {}

UiSymbolsReader::UiSymbolsReader(const char*) {}
UiSymbolsReader::~UiSymbolsReader() {}
bool UiSymbolsReader::read_latest(UiSymbolsBlob&) const { return false; }

#endif

} // namespace hft
