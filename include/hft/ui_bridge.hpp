#pragma once
// UI bridge v2: zero-lock cross-process channel between the trading engine
// and the desktop UI (hft_ui). One Windows named file mapping, three zones:
//
//   1. Snapshot — seqlock-protected POD blob (UiSnapshot) refreshed ~100 ms
//                  by the engine; UI retries on a torn seq.
//   2. Audit ring — fixed-size ring of UiAuditEvent (engine overwrites,
//                  UI keeps its own read cursor, lags = dropped+counted).
//   3. Command ring — UI->engine direction (the ONLY control path): UI
//                  writes UiCommand records (start/stop/flatten/...), the
//                  engine drains one per loop iteration. A UI restart resets
//                  the write cursor; the engine detects the rewind and
//                  re-syncs. Engine NEVER blocks on this ring.
//
// The trading engine never blocks on any of these; a UI crash has zero
// trading impact.

#include <cstdint>
#include <cstddef>

namespace hft {

constexpr std::uint32_t kUiBridgeMagic = 0x48554932u; // "HUI2"
constexpr std::uint32_t kUiBridgeVersion = 2;
constexpr std::size_t   kUiSymSlots = 32;
constexpr std::size_t   kUiAuditCapacity = 4096;
constexpr std::size_t   kUiCommandCapacity = 256;
constexpr const wchar_t* kUiBridgeName = L"hft_ui_bridge_v2";

// Processor types (engine strategy kinds exposed to the UI)
enum class UiProcKind : std::int32_t {
    None = 0,
    OneLeg = 1,      // momentum arbitrage (fast leads, slow executes)
    TwoLegHedge = 2, // cross-broker mirror pair w/ orphan revert
    MLAlpha = 3,     // linear scorer + online learner
};

struct UiProcOneLeg {
    float fast_px = 0;         // fast venue last bid
    float slow_px = 0;         // slow venue last bid
    float gap_pts = 0;         // fast - slow, points
    float min_gap_pts = 0;     // entry threshold
};

struct UiProcTwoLeg {
    float a_bid = 0, a_ask = 0;   // broker A quotes
    float b_bid = 0, b_ask = 0;   // broker B quotes
    float entry_gap_pts = 0;      // locked gap at pair open (0 = flat)
    float combined_pts = 0;       // current gap-narrowing profit, points
    float combined_target = 0;    // take-profit threshold, points
    float leg_tp = 0, leg_sl = 0; // per-leg MaxTP/SL arming thresholds
    std::int32_t armed = 0;       // a leg met its MaxTP/SL (latch)
    std::int32_t stack = 0;       // open legs on this engine (hedging)
    std::int32_t stack_max = 0;   // max_open_positions
};

struct UiProcML {
    float w0 = 0, w1 = 0, w2 = 0, w3 = 0;
    float b = 0, threshold = 0;
    float last_score = 0;
    std::uint64_t online_updates = 0;
};

// Fixed-layout snapshot blob (POD, no pointers). Values mirror MetricsSnap
// plus per-processor live state for the first active processor.
struct UiSnapshot {
    std::uint64_t ts_ns = 0;
    std::uint64_t uptime_ns = 0;
    std::int32_t  ready = 0;
    std::int32_t  entries_enabled = 0;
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
    // processor block (first active engine's strategy state)
    std::int32_t proc_kind = static_cast<std::int32_t>(UiProcKind::None);
    char         proc_name[16] = {};
    char         proc_symbol[16] = {};
    std::int32_t proc_stopped = 0;   // start/stop control state
    std::int32_t proc_armed = 0;     // twoleg: leg TP/SL latch
    std::int32_t proc_open_tickets = 0;
    UiProcOneLeg one_leg{};
    UiProcTwoLeg two_leg{};
    UiProcML     ml{};
};

// Audit event (fixed size): one notable engine event for the UI trail.
struct UiAuditEvent {
    std::uint64_t ts_ns = 0;
    std::uint32_t kind = 0;              // UiAuditKind
    std::uint32_t value = 0;             // optional numeric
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

// UI->engine command (fixed size). The engine drains one per loop iteration.
struct UiCommand {
    std::uint64_t ts_ns = 0;
    std::uint32_t kind = 0;              // UiCommandKind
    char          engine[16] = {};       // target engine name ("" = all)
};

enum UiCommandKind : std::uint32_t {
    UiCmdNone = 0,
    UiCmdStrategyStart = 1,
    UiCmdStrategyStop = 2,
    UiCmdFlattenAll = 3,
    UiCmdPauseEntries = 4,
    UiCmdResumeEntries = 5,
    // Graceful engine stop requested by the desktop launcher. Additive on
    // purpose: the UiCommand record layout is unchanged, and engines built
    // before this kind ignore it. The engine blocks new entries when it
    // drains this command, breaks before the next trading step, and never
    // auto-flattens on stop.
    UiCmdEngineShutdown = 6,
};

// Shared-memory layout (offsets computed, single allocation)
struct UiBridgeHeader {
    std::uint32_t magic = kUiBridgeMagic;
    std::uint32_t version = kUiBridgeVersion;
    std::uint64_t snap_seq = 0;          // seqlock: odd = writer mid-update
    std::uint64_t audit_write_idx = 0;   // total audit events ever written
    std::uint64_t cmd_write_idx = 0;     // total commands ever written (UI)
};

struct UiCommandHeader {
    std::uint64_t cmd_write_idx = 0;     // written by the UI only
};

class UiPublisher {
public:
    explicit UiPublisher(const char* ns = nullptr); // named mapping (+ns)
    ~UiPublisher();
    UiPublisher(const UiPublisher&) = delete;
    UiPublisher& operator=(const UiPublisher&) = delete;

    void publish(const UiSnapshot& snap);            // seqlock write
    void push_audit(std::uint32_t kind, const char* engine,
                    const char* text, std::uint32_t value = 0);
    // engine-side: drain pending UI commands (one handler call per command);
    // a UI restart rewinds the write cursor and this re-syncs automatically
    template <typename Handler>
    void drain_commands(Handler&& handler) {
        if (cmd_hdr_ == nullptr || cmd_ring_ == nullptr) return;
        if (cmd_read_idx_ > cmd_hdr_->cmd_write_idx) cmd_read_idx_ = 0;
        while (cmd_read_idx_ < cmd_hdr_->cmd_write_idx) {
            handler(cmd_ring_[cmd_read_idx_ % kUiCommandCapacity]);
            ++cmd_read_idx_;
        }
    }

private:
    void*  mapping_ = nullptr;
    void*  base_ = nullptr;
    UiBridgeHeader* hdr_ = nullptr;
    UiSnapshot*     snap_ = nullptr;
    UiAuditEvent*   audit_ = nullptr;
    UiCommandHeader* cmd_hdr_ = nullptr;
    UiCommand*      cmd_ring_ = nullptr;
    std::uint64_t   cmd_read_idx_ = 0;
    friend class UiControls;
};

class UiControls {
public:
    explicit UiControls(const char* ns = nullptr);  // UI: open mapping read-write
    ~UiControls();
    UiControls(const UiControls&) = delete;
    UiControls& operator=(const UiControls&) = delete;
    bool valid() const noexcept;         // impl in ui_bridge.cpp
    void push_command(std::uint32_t kind, const char* engine = "");

private:
    void*  mapping_ = nullptr;
    void*  base_ = nullptr;
    UiBridgeHeader* hdr_ = nullptr;
    UiCommandHeader* cmd_hdr_ = nullptr;
    UiCommand*      cmd_ring_ = nullptr;
};

class UiReader {
public:
    explicit UiReader(const char* ns = nullptr);    // opens existing mapping
    ~UiReader();
    UiReader(const UiReader&) = delete;
    UiReader& operator=(const UiReader&) = delete;

    bool valid() const noexcept { return mapping_ != nullptr; }
    bool read_latest(UiSnapshot& out) const;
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
