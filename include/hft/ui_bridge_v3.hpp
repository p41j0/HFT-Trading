#pragma once
// Additive UI bridge v3: per-strategy-instance (tab) snapshot + commands.
//
// hft_ui_bridge_v2 and hft_ui_meta_v1 are frozen layouts consumed by the live
// UI. This mapping sits NEXT TO them: it never changes their sizes or offsets.
// An old UI simply ignores hft_ui_bridge_v3; a new UI degrades to v2 if the
// engine does not create it.
//
// One writer (engine) publishes an immutable array of instance rows. The UI
// reads seqlock-protected snapshots and writes fixed-size commands into a
// separate ring. Trading never blocks on the UI: a full ring drops commands
// visibly and every transition is still validated by the engine.

#include <cstddef>
#include <cstdint>

namespace hft {

constexpr std::uint32_t kUiBridgeV3Magic = 0x48554933u; // "HUI3"
constexpr std::uint32_t kUiBridgeV3Version = 3;
constexpr std::size_t   kUiV3MaxInstances = 32;
constexpr std::size_t   kUiV3CommandCapacity = 256;
constexpr std::size_t   kUiV3NameLen = 48;
constexpr std::size_t   kUiV3SymbolLen = 16;
constexpr std::size_t   kUiV3StrategyLen = 16;
constexpr std::size_t   kUiV3SchedulerLen = 16;
constexpr std::size_t   kUiV3PresetLen = 96;
constexpr std::size_t   kUiV3ArgLen = 64;
constexpr const wchar_t* kUiBridgeV3Name = L"hft_ui_bridge_v3";

enum UiInstanceStateV3 : std::int32_t {
    UiInstanceStateStoppedV3 = 0,
    UiInstanceStateRunningV3 = 1,
    UiInstanceStatePausedV3 = 2,
};

enum UiInstanceCmdKindV3 : std::uint32_t {
    UiInstanceCmdNoneV3 = 0,
    UiInstanceCmdStartV3 = 1,
    UiInstanceCmdStopV3 = 2,
    UiInstanceCmdPauseV3 = 3,
    UiInstanceCmdResumeV3 = 4,
    UiInstanceCmdSavePresetV3 = 5,
    UiInstanceCmdLoadPresetV3 = 6,
    UiInstanceCmdCloneV3 = 7,
    UiInstanceCmdFlattenV3 = 8,
};

// Fixed-layout row, no pointers. Strings are NUL-terminated ASCII, truncated
// by the engine at publish time. Floats are display-only copies of the exact
// fixed-point PositionKeeper integers.
struct UiInstanceV3 {
    char           name[kUiV3NameLen] = {};
    char           symbol[kUiV3SymbolLen] = {};
    char           strategy[kUiV3StrategyLen] = {};
    char           scheduler[kUiV3SchedulerLen] = {};
    char           preset[kUiV3PresetLen] = {};
    std::int32_t   state = UiInstanceStateStoppedV3;
    std::int32_t   paired = 0;       // pair-book strategy, not live-cloneable
    std::int32_t   schedule_state = 0;
    std::int32_t   reserved = 0;
    std::uint32_t  trade_venue = 0;
    std::uint64_t  state_since_ns = 0;
    std::uint64_t  signals = 0;
    std::uint64_t  orders = 0;
    std::uint64_t  fills = 0;
    std::uint64_t  closes = 0;
    double         realized_points = 0.0;
    double         floating_points = 0.0;
    double         realized_currency = 0.0;
    double         floating_currency = 0.0;
    double         mark_px = 0.0;
    std::int64_t   schedule_next_ns = 0;
};

struct UiInstanceBlobV3 {
    std::uint64_t ts_ns = 0;
    std::int32_t  ready = 0;
    std::int32_t  entries_enabled = 0;
    std::int32_t  entries_paused = 0;
    std::int32_t  provider_ready = 0;
    std::int32_t  instance_count = 0;
    std::int32_t  max_instances = 0;
    std::int32_t  schedule_enabled = 0;
    std::uint32_t reserved = 0;
    double        account_equity = 0.0;
    double        session_profit_currency = 0.0;
    double        session_profit_points = 0.0;
    UiInstanceV3  instances[kUiV3MaxInstances]{};
};

struct UiInstanceCommandV3 {
    std::uint64_t ts_ns = 0;
    std::uint32_t kind = UiInstanceCmdNoneV3;
    std::uint32_t reserved = 0;
    char          instance[kUiV3NameLen] = {};
    char          arg[kUiV3ArgLen] = {};
};

struct UiBridgeV3Header {
    std::uint32_t magic = kUiBridgeV3Magic;
    std::uint32_t version = kUiBridgeV3Version;
    std::uint64_t snap_seq = 0;      // odd = writer mid-update
    std::uint64_t cmd_write_idx = 0; // UI only
};

struct UiBridgeV3Shm {
    UiBridgeV3Header header{};
    UiInstanceBlobV3 blob{};
    UiInstanceCommandV3 commands[kUiV3CommandCapacity]{};
};

class UiInstancePublisherV3 {
public:
    explicit UiInstancePublisherV3(const char* ns = nullptr);
    ~UiInstancePublisherV3();
    UiInstancePublisherV3(const UiInstancePublisherV3&) = delete;
    UiInstancePublisherV3& operator=(const UiInstancePublisherV3&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    void publish(const UiInstanceBlobV3& blob);

    template <typename Handler>
    void drain_commands(Handler&& handler) {
        if (shm_ == nullptr) return;
        if (cmd_read_idx_ > shm_->header.cmd_write_idx) cmd_read_idx_ = 0;
        while (cmd_read_idx_ < shm_->header.cmd_write_idx) {
            handler(shm_->commands[cmd_read_idx_ % kUiV3CommandCapacity]);
            ++cmd_read_idx_;
        }
    }

private:
    void*             mapping_ = nullptr;
    UiBridgeV3Shm*    shm_ = nullptr;
    std::uint64_t     cmd_read_idx_ = 0;
};

class UiInstanceControlsV3 {
public:
    explicit UiInstanceControlsV3(const char* ns = nullptr);
    ~UiInstanceControlsV3();
    UiInstanceControlsV3(const UiInstanceControlsV3&) = delete;
    UiInstanceControlsV3& operator=(const UiInstanceControlsV3&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    std::uint64_t command_write_idx() const noexcept;
    void push_command(std::uint32_t kind, const char* instance,
                      const char* arg = nullptr);

private:
    void*          mapping_ = nullptr;
    UiBridgeV3Shm* shm_ = nullptr;
};

class UiInstanceReaderV3 {
public:
    explicit UiInstanceReaderV3(const char* ns = nullptr);
    ~UiInstanceReaderV3();
    UiInstanceReaderV3(const UiInstanceReaderV3&) = delete;
    UiInstanceReaderV3& operator=(const UiInstanceReaderV3&) = delete;

    bool valid() const noexcept { return shm_ != nullptr; }
    bool read_latest(UiInstanceBlobV3& out) const;

private:
    void*                  mapping_ = nullptr;
    const UiBridgeV3Shm*   shm_ = nullptr;
};

} // namespace hft
