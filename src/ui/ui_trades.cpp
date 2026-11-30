#include "hft/ui_trades.hpp"

#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace hft {

namespace {

#ifdef _WIN32
std::wstring trade_mapping_name(const wchar_t* base, const char* ns) {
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

#ifdef _WIN32

UiTradePublisher::UiTradePublisher(const char* ns) {
    HANDLE map = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(UiTradesShm)),
        trade_mapping_name(kUiTradesName, ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = static_cast<UiTradesShm*>(base);
    // A new engine process owns the journal; start from row zero.
    ZeroMemory(base, sizeof(UiTradesShm));
    shm_->magic = kUiTradesMagic;
    shm_->version = kUiTradesVersion;
    total_ = 0;
}

UiTradePublisher::~UiTradePublisher() {
    if (shm_ != nullptr) UnmapViewOfFile(shm_);
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

void UiTradePublisher::publish(const UiTradeRow& row) {
    if (shm_ == nullptr) return;
    const std::uint64_t seq = shm_->seq;
    shm_->seq = seq + 1;
    shm_->rows[total_ % kUiTradesRing] = row;
    ++total_;
    shm_->total = total_;
    shm_->seq = seq + 2;
}

UiTradeReader::UiTradeReader(const char* ns) {
    HANDLE map = OpenFileMappingW(
        FILE_MAP_READ, FALSE,
        trade_mapping_name(kUiTradesName, ns).c_str());
    if (map == nullptr) return;
    void* base = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (base == nullptr) {
        CloseHandle(map);
        return;
    }
    auto* shm = static_cast<const UiTradesShm*>(base);
    if (shm->magic != kUiTradesMagic || shm->version != kUiTradesVersion) {
        UnmapViewOfFile(base);
        CloseHandle(map);
        return;
    }
    mapping_ = map;
    shm_ = shm;
}

UiTradeReader::~UiTradeReader() {
    if (shm_ != nullptr) UnmapViewOfFile(const_cast<UiTradesShm*>(shm_));
    if (mapping_ != nullptr) CloseHandle(static_cast<HANDLE>(mapping_));
}

bool UiTradeReader::read_latest(UiTradesBlob& out) const {
    if (shm_ == nullptr) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::uint64_t s1 = shm_->seq;
        if ((s1 & 1ULL) != 0) {
            Sleep(0);
            continue;
        }
        const std::uint64_t total = shm_->total;
        const std::uint32_t count = static_cast<std::uint32_t>(
            total < kUiTradesRing ? total : kUiTradesRing);
        const std::uint64_t first = total - count;
        for (std::uint32_t i = 0; i < count; ++i) {
            out.rows[i] = shm_->rows[(first + i) % kUiTradesRing];
        }
        out.total = total;
        out.count = count;
        const std::uint64_t s2 = shm_->seq;
        if (s1 == s2) return true;
        Sleep(0);
    }
    return false;
}

#else

UiTradePublisher::UiTradePublisher(const char*) {}
UiTradePublisher::~UiTradePublisher() {}
void UiTradePublisher::publish(const UiTradeRow&) {}

UiTradeReader::UiTradeReader(const char*) {}
UiTradeReader::~UiTradeReader() {}
bool UiTradeReader::read_latest(UiTradesBlob&) const { return false; }

#endif

} // namespace hft
