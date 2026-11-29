#include "hft/ui_bridge_v3.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace hft {
namespace {

// Optional namespace keeps live and replay engines (and their UIs) apart.
std::wstring bridge_name_v3(const char* ns) {
    std::wstring name = kUiBridgeV3Name;
    if (ns != nullptr && ns[0] != '\0') {
        name += L"_";
        for (const char* p = ns; *p != '\0'; ++p) {
            name.push_back(static_cast<wchar_t>(
                static_cast<unsigned char>(*p)));
        }
    }
    return name;
}

} // namespace

#ifdef _WIN32

UiInstancePublisherV3::UiInstancePublisherV3(const char* ns) {
    const std::wstring name = bridge_name_v3(ns);
    HANDLE mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>((sizeof(UiBridgeV3Shm) >> 32) & 0xFFFFFFFFu),
        static_cast<DWORD>(sizeof(UiBridgeV3Shm) & 0xFFFFFFFFu),
        name.c_str());
    if (mapping == nullptr) return;
    void* base = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                               sizeof(UiBridgeV3Shm));
    if (base == nullptr) {
        CloseHandle(mapping);
        return;
    }
    mapping_ = mapping;
    shm_ = static_cast<UiBridgeV3Shm*>(base);
    if (shm_->header.magic != kUiBridgeV3Magic ||
        shm_->header.version != kUiBridgeV3Version) {
        ZeroMemory(base, sizeof(UiBridgeV3Shm));
        shm_->header.magic = kUiBridgeV3Magic;
        shm_->header.version = kUiBridgeV3Version;
    }
    // Commands are instantaneous control. A restarted engine must never
    // replay a stop/load addressed to the previous process generation.
    cmd_read_idx_ = shm_->header.cmd_write_idx;
}

UiInstancePublisherV3::~UiInstancePublisherV3() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

void UiInstancePublisherV3::publish(const UiInstanceBlobV3& blob) {
    if (shm_ == nullptr) return;
    const std::uint64_t seq = shm_->header.snap_seq;
    shm_->header.snap_seq = seq + 1;
    std::memcpy(&shm_->blob, &blob, sizeof(UiInstanceBlobV3));
    shm_->header.snap_seq = seq + 2;
}

UiInstanceControlsV3::UiInstanceControlsV3(const char* ns) {
    const std::wstring name = bridge_name_v3(ns);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE,
                                      name.c_str());
    if (mapping == nullptr) return;
    void* base = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                               sizeof(UiBridgeV3Shm));
    if (base == nullptr) {
        CloseHandle(mapping);
        return;
    }
    UiBridgeV3Shm* shm = static_cast<UiBridgeV3Shm*>(base);
    if (shm->header.magic != kUiBridgeV3Magic ||
        shm->header.version != kUiBridgeV3Version) {
        UnmapViewOfFile(base);
        CloseHandle(mapping);
        return;
    }
    mapping_ = mapping;
    shm_ = shm;
}

UiInstanceControlsV3::~UiInstanceControlsV3() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

std::uint64_t UiInstanceControlsV3::command_write_idx() const noexcept {
    return shm_ != nullptr ? shm_->header.cmd_write_idx : 0;
}

void UiInstanceControlsV3::push_command(std::uint32_t kind,
                                        const char* instance,
                                        const char* arg) {
    if (shm_ == nullptr) return;
    const std::uint64_t idx = shm_->header.cmd_write_idx;
    UiInstanceCommandV3 cmd{};
    cmd.ts_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    cmd.kind = kind;
    std::snprintf(cmd.instance, sizeof(cmd.instance), "%s",
                  instance != nullptr ? instance : "");
    std::snprintf(cmd.arg, sizeof(cmd.arg), "%s",
                  arg != nullptr ? arg : "");
    shm_->commands[idx % kUiV3CommandCapacity] = cmd;
    MemoryBarrier();
    shm_->header.cmd_write_idx = idx + 1;
}

UiInstanceReaderV3::UiInstanceReaderV3(const char* ns) {
    const std::wstring name = bridge_name_v3(ns);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
    if (mapping == nullptr) return;
    void* base = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0,
                              sizeof(UiBridgeV3Shm));
    if (base == nullptr) {
        CloseHandle(mapping);
        return;
    }
    const UiBridgeV3Shm* v3shm = static_cast<const UiBridgeV3Shm*>(base);
    if (v3shm->header.magic != kUiBridgeV3Magic ||
        v3shm->header.version != kUiBridgeV3Version) {
        UnmapViewOfFile(base);
        CloseHandle(mapping);
        return;
    }
    mapping_ = mapping;
    shm_ = v3shm;
}

UiInstanceReaderV3::~UiInstanceReaderV3() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

bool UiInstanceReaderV3::read_latest(UiInstanceBlobV3& out) const {
    if (shm_ == nullptr) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::uint64_t seq = shm_->header.snap_seq;
        if ((seq & 1u) != 0u) {
            Sleep(0);
            continue;
        }
        std::memcpy(&out, &shm_->blob, sizeof(UiInstanceBlobV3));
        const std::uint64_t check = shm_->header.snap_seq;
        if (seq == check) return seq != 0;
        Sleep(0);
    }
    return false;
}

#else // headless builds: the bridge is a safe no-op

UiInstancePublisherV3::UiInstancePublisherV3(const char*) {}
UiInstancePublisherV3::~UiInstancePublisherV3() {}
void UiInstancePublisherV3::publish(const UiInstanceBlobV3&) {}

UiInstanceControlsV3::UiInstanceControlsV3(const char*) {}
UiInstanceControlsV3::~UiInstanceControlsV3() {}
std::uint64_t UiInstanceControlsV3::command_write_idx() const noexcept {
    return 0;
}
void UiInstanceControlsV3::push_command(std::uint32_t, const char*,
                                        const char*) {}

UiInstanceReaderV3::UiInstanceReaderV3(const char*) {}
UiInstanceReaderV3::~UiInstanceReaderV3() {}
bool UiInstanceReaderV3::read_latest(UiInstanceBlobV3&) const { return false; }

#endif // _WIN32

} // namespace hft
