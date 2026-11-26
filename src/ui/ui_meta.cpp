#include "hft/ui_meta.hpp"

#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace hft {

namespace {
// Optional namespace, same convention as hft_ui_bridge_v2: keeps a replay
// engine and a live engine from publishing identity to the same UI.
std::wstring meta_name(const char* ns) {
    std::wstring n = kUiMetaName;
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

UiMetaPublisher::UiMetaPublisher(const char* ns) {
    HANDLE map = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(UiMetaShm)), meta_name(ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = static_cast<UiMetaShm*>(base);
    if (shm_->magic != kUiMetaMagic || shm_->version != kUiMetaVersion) {
        ZeroMemory(base, sizeof(UiMetaShm));
        shm_->magic = kUiMetaMagic;
        shm_->version = kUiMetaVersion;
    } else if ((shm_->seq & 1ULL) != 0) {
        // A previous publisher died mid-write (odd seq). No reader can recover
        // that generation, so start a clean one instead of publishing one
        // update that is permanently torn.
        shm_->seq = 0;
    }
}

UiMetaPublisher::~UiMetaPublisher() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

void UiMetaPublisher::publish(const UiMetaBlob& blob) {
    if (shm_ == nullptr) return;
    const std::uint64_t seq = shm_->seq;
    shm_->seq = seq + 1; // odd: writer mid-update
    shm_->blob = blob;
    shm_->seq = seq + 2; // even: stable
}

UiMetaReader::UiMetaReader(const char* ns) {
    HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, meta_name(ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    auto* shm = static_cast<UiMetaShm*>(base);
    if (shm->magic != kUiMetaMagic || shm->version != kUiMetaVersion) {
        UnmapViewOfFile(base);
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = shm;
}

UiMetaReader::~UiMetaReader() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

bool UiMetaReader::read_latest(UiMetaBlob& out) const {
    if (shm_ == nullptr) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::uint64_t s1 = shm_->seq;
        if ((s1 & 1) != 0) {
            Sleep(0);
            continue;
        }
        if (s1 == 0) return false; // publisher created but not written yet
        out = shm_->blob;
        const std::uint64_t s2 = shm_->seq;
        if (s1 == s2) return true;
        Sleep(0);
    }
    return false;
}

#else // non-Windows: headless engine, no UI metadata bridge

UiMetaPublisher::UiMetaPublisher(const char*) {}
UiMetaPublisher::~UiMetaPublisher() {}
void UiMetaPublisher::publish(const UiMetaBlob&) {}

UiMetaReader::UiMetaReader(const char*) {}
UiMetaReader::~UiMetaReader() {}
bool UiMetaReader::read_latest(UiMetaBlob&) const { return false; }

#endif

} // namespace hft
