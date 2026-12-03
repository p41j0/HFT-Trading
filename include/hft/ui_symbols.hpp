#pragma once
// Additive UI symbol-list bridge (hft_ui_symbols_v1).
//
// hft_ui_bridge_v2, hft_ui_meta_v1, hft_ui_bridge_v3 and hft_ui_trades_v1 are
// consumed by the live engine/desktop pair and stay byte-for-byte frozen. This
// mapping sits next to them: the engine publishes the Market Watch names each
// EA terminal actually exposes, so the Strategy Trading panel can offer the
// broker's real symbols ("XAUUSDecn", "EURUSD.p") instead of asking the
// operator to type a suffix.
//
// An old UI ignores this mapping. A new UI degrades to the config `symbols`
// list when it is absent, and says the list is unavailable rather than
// inventing names.
//
// Seqlock discipline is the same as the other mappings: odd seq = writer
// mid-update; a reader retries a torn read. Single writer, many readers.

#include <cstddef>
#include <cstdint>

namespace hft {

constexpr std::uint32_t kUiSymbolsMagic   = 0x55534D31u; // "USM1"
constexpr std::uint32_t kUiSymbolsVersion = 1;
constexpr const wchar_t* kUiSymbolsName   = L"hft_ui_symbols_v1";

constexpr std::size_t kUiSymbolVenues   = 4;    // venues 2..5
constexpr std::size_t kUiSymbolsPerVenue = 256;
constexpr std::size_t kUiSymbolNameLen  = 20;   // engine wire names are <= 11
constexpr std::size_t kUiSymbolNoteLen  = 24;   // connector/profile label

// One executor venue: the names its terminal exposes plus the wire symbol the
// engine is actually using on it (`active_wire`, "" when none). `active_wire`
// is what lets Processors show the real instrument instead of a guess.
struct UiSymbolVenue {
    std::uint32_t venue_id = 0;
    std::int32_t  count    = 0;   // 0 = list unavailable / not requested yet
    std::int32_t  complete = 0;   // 1 = terminal answered SYMBOLEND
    std::int32_t  reserved = 0;
    std::uint64_t ts_ns    = 0;
    char          note[kUiSymbolNoteLen] = {};
    char          active_wire[kUiSymbolNameLen] = {};
    char          names[kUiSymbolsPerVenue][kUiSymbolNameLen] = {};
};

struct UiSymbolsBlob {
    std::uint64_t  ts_ns = 0;
    std::uint32_t  venue_count = 0;
    std::uint32_t  reserved = 0;
    UiSymbolVenue  venues[kUiSymbolVenues]{};
};

struct UiSymbolsShm {
    std::uint32_t  magic = kUiSymbolsMagic;
    std::uint32_t  version = kUiSymbolsVersion;
    std::uint64_t  seq = 0;
    UiSymbolsBlob  blob{};
};

class UiSymbolsPublisher {
public:
    explicit UiSymbolsPublisher(const char* ns = nullptr);
    ~UiSymbolsPublisher();
    UiSymbolsPublisher(const UiSymbolsPublisher&) = delete;
    UiSymbolsPublisher& operator=(const UiSymbolsPublisher&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    void publish(const UiSymbolsBlob& blob);

private:
    void*          mapping_ = nullptr;
    UiSymbolsShm*  shm_ = nullptr;
};

class UiSymbolsReader {
public:
    explicit UiSymbolsReader(const char* ns = nullptr);
    ~UiSymbolsReader();
    UiSymbolsReader(const UiSymbolsReader&) = delete;
    UiSymbolsReader& operator=(const UiSymbolsReader&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    bool read_latest(UiSymbolsBlob& out) const;

private:
    void*               mapping_ = nullptr;
    const UiSymbolsShm* shm_ = nullptr;
};

// Case-sensitive lookup of `name` in one venue row. A terminal symbol name is
// an identifier, not prose: folding case could accept "xauusd" while the
// terminal only knows "XAUUSD".
bool ui_symbol_venue_has(const UiSymbolVenue& venue,
                         const char* name) noexcept;

const UiSymbolVenue* ui_symbols_find_venue(const UiSymbolsBlob& blob,
                                           std::uint32_t venue_id) noexcept;

} // namespace hft
