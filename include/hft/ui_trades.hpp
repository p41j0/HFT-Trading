#pragma once
// Additive UI trade journal (hft_ui_trades_v1).
//
// hft_ui_bridge_v2, hft_ui_meta_v1 and hft_ui_bridge_v3 are consumed by the
// live engine/desktop pair and stay byte-for-byte frozen. This mapping sits
// next to them: an engine publishes one fixed-size row per confirmed close,
// an old UI ignores it, and a new UI degrades to the audit-derived view when
// it is absent.
//
// The ring is seqlock-protected: odd seq = writer mid-update. The writer
// only overwrites the oldest slot, so a reader that sees an even seq got a
// stable window. No pointers, no heap, no engine blocking on the UI.

#include <cstddef>
#include <cstdint>

namespace hft {

constexpr std::uint32_t kUiTradesMagic = 0x55545231u; // "UTR1"
constexpr std::uint32_t kUiTradesVersion = 1;
constexpr std::size_t   kUiTradesRing = 256;
constexpr std::size_t   kUiTradeEngineLen = 16;
constexpr std::size_t   kUiTradeSymbolLen = 16;
constexpr std::size_t   kUiTradeReasonLen = 48;
constexpr const wchar_t* kUiTradesName = L"hft_ui_trades_v1";

// One confirmed close. Prices and lots keep the engine fixed-point values so
// the UI never has to trust a double for identity; the floating fields are
// display-only derived values.
struct UiTradeRow {
    std::uint64_t close_ns = 0;
    std::uint64_t open_ns = 0;
    std::int64_t  entry_px = 0;
    std::int64_t  exit_px = 0;
    std::int64_t  requested_px = 0;
    std::int64_t  lots = 0;
    std::int32_t  side = 0;
    std::int32_t  venue = 0;
    std::int32_t  reserved = 0;
    double        pnl_points = 0.0;
    double        pnl_currency = 0.0;
    double        entry_slip_pts = 0.0;
    double        exit_slip_pts = 0.0;
    double        exec_entry_ms = 0.0;
    double        exec_exit_ms = 0.0;
    double        hold_ms = 0.0;
    double        gap_pts = 0.0;
    char          engine[kUiTradeEngineLen] = {};
    char          symbol[kUiTradeSymbolLen] = {};
    char          reason[kUiTradeReasonLen] = {};
};

struct UiTradesShm {
    std::uint32_t magic = kUiTradesMagic;
    std::uint32_t version = kUiTradesVersion;
    std::uint64_t seq = 0;
    std::uint64_t total = 0;
    UiTradeRow    rows[kUiTradesRing];
};

struct UiTradesBlob {
    std::uint64_t total = 0;
    std::uint32_t count = 0;
    UiTradeRow    rows[kUiTradesRing];
};

class UiTradePublisher {
public:
    explicit UiTradePublisher(const char* ns = nullptr);
    ~UiTradePublisher();
    UiTradePublisher(const UiTradePublisher&) = delete;
    UiTradePublisher& operator=(const UiTradePublisher&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    void publish(const UiTradeRow& row);

private:
    void*        mapping_ = nullptr;
    UiTradesShm* shm_ = nullptr;
    std::uint64_t total_ = 0;
};

class UiTradeReader {
public:
    explicit UiTradeReader(const char* ns = nullptr);
    ~UiTradeReader();
    UiTradeReader(const UiTradeReader&) = delete;
    UiTradeReader& operator=(const UiTradeReader&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    bool read_latest(UiTradesBlob& out) const;

private:
    void*             mapping_ = nullptr;
    const UiTradesShm* shm_ = nullptr;
};

} // namespace hft
