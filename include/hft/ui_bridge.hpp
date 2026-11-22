#pragma once
// UI bridge: zero-lock cross-process channel between the trading engine and
// the desktop UI (hft_ui). The ENGINE is the single writer; the UI only
// reads. Two channels in one Windows named file mapping:
//
//   1. Snapshot  — a seqlock-protected POD blob (UiSnapshot) refreshed every
//                  ~100 ms by the engine. Readers retry on a torn seq.
//   2. Audit ring— a fixed-size ring of UiAuditEvent records; the engine
//                  overwrites, the UI keeps its own read cursor and counts
//                  overwrites (never blocks the writer).
//
// Design rules (see docs/ui.md): no locks the engine can contend on, no
// allocations on the hot path, the UI crashing must never affect trading.
// Windows-only (the MT5 desktop stack is Windows; Linux headless runs
// without a bridge).

#include <cstdint>
#include <cstddef>

namespace hft {

constexpr std::uint32_t kUiBridgeMagic = 0x48554931u; // "HUI1"
constexpr std::uint32_t kUiBridgeVersion = 1;
constexpr std::size_t   kUiSymSlots = 32;
constexpr std::size_t   kUiAuditCapacity = 4096;
constexpr const wchar_t* kUiBridgeName = L"hft_ui_bridge_v1";

// Fixed-layout snapshot blob (POD, no pointers). Values mirror MetricsSnap.
struct UiSnapshot {
    std::uint64_t ts_ns = 0;
    std::uint64_t uptime_ns = 0;
    int           ready = 0;             // startup readiness gate state
    int           entries_enabled = 0;
    // global counters
    std::uint64_t ticks_popped = 0, ticks_pushed = 0;
    std::uint64_t orders_sent = 0, fills = 0, rejects = 0;
    std::uint64_t risk_rejected = 0, stale_gated = 0, unmatched = 0;
    std::int64_t  latency_sum_ns = 0;
    std::uint64_t latency_n = 0, latency_max_ns = 0;
    std::uint64_t ml_updates = 0, ml_promotions = 0, ml_checkpoints = 0;
    // per-symbol slots
    struct Sym {
        char          name[16] = {};
        std::int64_t  net_lots = 0;
        std::uint64_t orders = 0, fills = 0, rejects = 0, closes = 0;
        std::int64_t  realized_cents = 0;
        std::int32_t  active = 0;
    };
    Sym sym[kUiSymSlots];
};

// Audit event (fixed size): one notable engine event for the UI trail.
struct UiAuditEvent {
    std::uint64_t ts_ns = 0;
    std::uint32_t kind = 0;              // UiAuditKind
    std::uint32_t value = 0;             // optional numeric (e.g. points)
    char          engine[16] = {};       // engine name ("BTCUSD/A")
    char          text[160] = {};        // short human-readable line
};

enum UiAuditKind : std::uint32_t {
    UiAudit_System = 0,
    UiAudit_Open = 1,
    UiAudit_Fill = 2,
    UiAudit_Reject = 3,
    UiAudit_Close = 4,
    UiAudit_Mirror = 5,
    UiAudit_Pair = 6,
    UiAudit_Revert = 7,
    UiAudit_Hold = 8,
    UiAudit_Skip = 9,
};

// Shared-memory layout (offsets computed, single allocation)
struct UiBridgeHeader {
    std::uint32_t magic = kUiBridgeMagic;
    std::uint32_t version = kUiBridgeVersion;
    std::uint64_t snap_seq = 0;          // seqlock: odd = writer mid-update
    std::uint64_t audit_write_idx = 0;   // total audit events ever written
    std::uint64_t audit_dropped = 0;     // (informational)
};

class UiPublisher {
public:
    UiPublisher();                       // creates the named file mapping
    ~UiPublisher();
    UiPublisher(const UiPublisher&) = delete;
    UiPublisher& operator=(const UiPublisher&) = delete;

    void publish(const UiSnapshot& snap);            // seqlock write
    void push_audit(std::uint32_t kind, const char* engine,
                    const char* text, std::uint32_t value = 0);

private:
    void*  mapping_ = nullptr;
    void*  base_ = nullptr;
    UiBridgeHeader* hdr_ = nullptr;
    UiSnapshot*     snap_ = nullptr;
    UiAuditEvent*   audit_ = nullptr;
};

class UiReader {
public:
    UiReader();                          // opens the existing mapping (or fails)
    ~UiReader();
    UiReader(const UiReader&) = delete;
    UiReader& operator=(const UiReader&) = delete;

    bool valid() const noexcept { return mapping_ != nullptr; }
    // Torn-read-safe snapshot copy (retries until stable). Returns false
    // while no writer has published yet.
    bool read_latest(UiSnapshot& out) const;
    // Drain up to max_events new audit events; returns how many were read.
    // Overwritten (missed) events are reported via *missed.
    std::size_t drain_audit(UiAuditEvent* out, std::size_t max_events,
                            std::uint64_t* missed = nullptr);

private:
    void*  mapping_ = nullptr;
    void*  base_ = nullptr;
    UiBridgeHeader* hdr_ = nullptr;
    UiSnapshot*     snap_ = nullptr;
    UiAuditEvent*   audit_ = nullptr;
    std::uint64_t   audit_read_idx_ = 0;
    bool            first_audit_read_ = true;
};

} // namespace hft
