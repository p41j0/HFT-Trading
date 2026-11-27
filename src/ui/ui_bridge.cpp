#include "hft/ui_bridge.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace hft {

namespace {
constexpr std::uint64_t kSnapBytes = static_cast<std::uint64_t>(sizeof(UiSnapshot));
constexpr std::uint64_t kAuditBytes =
    static_cast<std::uint64_t>(sizeof(UiAuditEvent)) * kUiAuditCapacity;
constexpr std::uint64_t kCmdBytes =
    static_cast<std::uint64_t>(sizeof(UiCommand)) * kUiCommandCapacity;
constexpr std::uint64_t kTotalBytes = sizeof(UiBridgeHeader) + kSnapBytes +
                                      kAuditBytes + sizeof(UiCommandHeader) +
                                      kCmdBytes;
constexpr std::uint64_t kCmdHdrOffset = sizeof(UiBridgeHeader) + kSnapBytes + kAuditBytes;

// Optional namespace keeps two engines (live + replay/backtest) and their
// UIs from sharing one bridge. nullptr/"" = the default production name.
std::wstring bridge_name(const char* ns) {
    std::wstring n = kUiBridgeName;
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

UiPublisher::UiPublisher(const char* ns) {
    HANDLE map = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(kTotalBytes), bridge_name(ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) { CloseHandle(map); return; }
    // handles stay alive for the process lifetime (no UnmapViewOfFile)
    mapping_ = map;
    base_ = base;
    hdr_ = static_cast<UiBridgeHeader*>(base);
    if (hdr_->magic != kUiBridgeMagic || hdr_->version != kUiBridgeVersion) {
        ZeroMemory(base, static_cast<std::size_t>(kTotalBytes));
        hdr_->magic = kUiBridgeMagic;
        hdr_->version = kUiBridgeVersion;
    }
    snap_ = reinterpret_cast<UiSnapshot*>(static_cast<char*>(base) +
                                          sizeof(UiBridgeHeader));
    audit_ = reinterpret_cast<UiAuditEvent*>(static_cast<char*>(base) +
                                             sizeof(UiBridgeHeader) + kSnapBytes);
    cmd_hdr_ = reinterpret_cast<UiCommandHeader*>(static_cast<char*>(base) +
                                                  kCmdHdrOffset);
    cmd_ring_ = reinterpret_cast<UiCommand*>(static_cast<char*>(base) +
                                             kCmdHdrOffset + sizeof(UiCommandHeader));
    // Commands are instantaneous control. A restarted engine must not replay
    // a flatten/pause that was addressed to the previous engine generation.
    cmd_read_idx_ = cmd_hdr_->cmd_write_idx;
}

UiPublisher::~UiPublisher() {
#ifdef _WIN32
    if (base_ != nullptr) UnmapViewOfFile(base_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
#endif
}

void UiPublisher::publish(const UiSnapshot& snap) {
    if (hdr_ == nullptr) return;
    const std::uint64_t seq = hdr_->snap_seq;
    hdr_->snap_seq = seq + 1;                    // odd: writer mid-update
    std::memcpy(snap_, &snap, sizeof(UiSnapshot));
    hdr_->snap_seq = seq + 2;                    // even: stable
}

void UiPublisher::push_audit(std::uint32_t kind, const char* engine,
                             const char* text, std::uint32_t value) {
    if (hdr_ == nullptr || audit_ == nullptr) return;
    const std::uint64_t idx = hdr_->audit_write_idx;
    UiAuditEvent& slot = audit_[idx % kUiAuditCapacity];
    UiAuditEvent ev{};
    ev.ts_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    ev.kind = kind;
    ev.value = value;
    std::snprintf(ev.engine, sizeof(ev.engine), "%s",
                  engine != nullptr ? engine : "");
    std::snprintf(ev.text, sizeof(ev.text), "%s", text != nullptr ? text : "");
    slot = ev;
    hdr_->audit_write_idx = idx + 1;
}

UiControls::UiControls(const char* ns) {
    HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, bridge_name(ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) { CloseHandle(map); return; }
    mapping_ = map;
    base_ = base;
    hdr_ = static_cast<UiBridgeHeader*>(base);
    if (hdr_->magic != kUiBridgeMagic) {
        UnmapViewOfFile(base);
        CloseHandle(map);
        mapping_ = nullptr;
        base_ = nullptr;
        hdr_ = nullptr;
        return;
    }
    cmd_hdr_ = reinterpret_cast<UiCommandHeader*>(static_cast<char*>(base) +
                                                  kCmdHdrOffset);
    cmd_ring_ = reinterpret_cast<UiCommand*>(static_cast<char*>(base) +
                                             kCmdHdrOffset + sizeof(UiCommandHeader));
}

UiControls::~UiControls() {
#ifdef _WIN32
    if (base_ != nullptr) UnmapViewOfFile(base_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
#endif
}

bool UiControls::valid() const noexcept { return mapping_ != nullptr; }

void UiControls::push_command(std::uint32_t kind, const char* engine) {
    if (cmd_hdr_ == nullptr || cmd_ring_ == nullptr) return;
    const std::uint64_t idx = cmd_hdr_->cmd_write_idx;
    UiCommand c{};
    c.ts_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    c.kind = kind;
    std::snprintf(c.engine, sizeof(c.engine), "%s",
                  engine != nullptr ? engine : "");
    cmd_ring_[idx % kUiCommandCapacity] = c;
    cmd_hdr_->cmd_write_idx = idx + 1;
}

UiReader::UiReader(const char* ns) {
    HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, bridge_name(ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (base == nullptr) { CloseHandle(map); return; }
    mapping_ = map;
    base_ = base;
    hdr_ = static_cast<UiBridgeHeader*>(base);
    if (hdr_->magic != kUiBridgeMagic) {
        UnmapViewOfFile(base);
        CloseHandle(map);
        mapping_ = nullptr;
        base_ = nullptr;
        hdr_ = nullptr;
        return;
    }
    snap_ = reinterpret_cast<UiSnapshot*>(static_cast<char*>(base) +
                                          sizeof(UiBridgeHeader));
    audit_ = reinterpret_cast<UiAuditEvent*>(static_cast<char*>(base) +
                                             sizeof(UiBridgeHeader) + kSnapBytes);
}

UiReader::~UiReader() {
#ifdef _WIN32
    if (base_ != nullptr) UnmapViewOfFile(base_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
#endif
}

bool UiReader::read_latest(UiSnapshot& out) const {
    if (hdr_ == nullptr) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::uint64_t s1 = hdr_->snap_seq;
        if ((s1 & 1) != 0) { Sleep(0); continue; }   // writer mid-update
        std::memcpy(&out, snap_, sizeof(UiSnapshot));
        const std::uint64_t s2 = hdr_->snap_seq;
        if (s1 == s2) return s1 != 0;                // stable + published
        Sleep(0);                                    // torn: retry
    }
    return false;
}

std::size_t UiReader::drain_audit(UiAuditEvent* out, std::size_t max_events,
                                  std::uint64_t* missed) {
    if (hdr_ == nullptr || audit_ == nullptr) return 0;
    const std::uint64_t write_idx = hdr_->audit_write_idx;
    if (first_audit_read_) {
        // attach: replay the latest backlog (up to one screen) so a UI
        // opened after the engine start still shows recent activity
        audit_read_idx_ = write_idx > max_events ? write_idx - max_events : 0;
        first_audit_read_ = false;
    }
    std::size_t n = 0;
    std::uint64_t missed_events = 0;
    for (std::uint64_t i = audit_read_idx_; i < write_idx; ++i) {
        if (n < max_events) {
            out[n] = audit_[i % kUiAuditCapacity];
            ++n;
        } else {
            ++missed_events;
        }
    }
    audit_read_idx_ = write_idx;
    if (missed != nullptr) *missed = missed_events;
    return n;
}

#else // non-Windows: no bridge (headless Linux runs without a UI)

UiPublisher::UiPublisher(const char* ns) {}
UiPublisher::~UiPublisher() {}
void UiPublisher::publish(const UiSnapshot&) {}
void UiPublisher::push_audit(std::uint32_t, const char*, const char*,
                             std::uint32_t) {}
UiControls::UiControls(const char* ns) {}
UiControls::~UiControls() {}
bool UiControls::valid() const noexcept { return false; }
void UiControls::push_command(std::uint32_t, const char*) {}
UiReader::UiReader(const char* ns) {}
UiReader::~UiReader() {}
bool UiReader::read_latest(UiSnapshot&) const { return false; }
std::size_t UiReader::drain_audit(UiAuditEvent*, std::size_t,
                                  std::uint64_t*) { return 0; }

#endif // _WIN32

} // namespace hft
