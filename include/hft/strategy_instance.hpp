#pragma once
// S3 Strategy Instance / tab runtime.
//
// A process can host N independent strategy instances. Each instance has a
// stable tab identity, an explicit lifecycle (stopped / running / paused), a
// portable .preset JSON file and its own P&L + signal counters.
//
// This layer is independent of the UI bridge: the engine owns the instances,
// the UI only observes and sends commands. hft_ui_bridge_v2 and hft_ui_meta_v1
// stay frozen; S26 uses a separate additive mapping.
//
// Preset rules:
//   - flat JSON only (no nested arrays), ASCII text, max 64 KiB;
//   - numbers are finite and bounded, names/symbols are length checked;
//   - credential-like keys are rejected, so a preset is never a password store;
//   - writes go through a sibling .tmp file and are re-read before rename;
//   - loading a preset never starts trading by itself. The caller decides.

#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hft {

enum class InstanceState : std::int32_t {
    Stopped = 0,
    Running = 1,
    Paused  = 2,
};

const char* instance_state_name(InstanceState state) noexcept;
bool        parse_instance_state(std::string_view text,
                                 InstanceState& out) noexcept;

// Read-only counters copied from the engine at publish time.
struct InstanceStats {
    std::uint64_t signals           = 0;
    std::uint64_t orders            = 0;
    std::uint64_t fills             = 0;
    std::uint64_t closes            = 0;
    double        realized_points   = 0.0;
    double        floating_points   = 0.0;
    double        realized_currency = 0.0;
    double        floating_currency = 0.0;
    double        mark_px           = 0.0;
    // S20 link diagnostics: the tab is bound to the process-wide UTC
    // schedule today; a future named schedule fills these the same way.
    std::int32_t  schedule_state    = 0;
    Nanos         schedule_next_ns  = 0;

    double pnl_points() const noexcept {
        return realized_points + floating_points;
    }
    double pnl_currency() const noexcept {
        return realized_currency + floating_currency;
    }
};

struct InstancePreset {
    static constexpr std::uint32_t kSchema = 1;
    static constexpr std::size_t   kMaxFileBytes = 65536;

    std::uint32_t schema = kSchema;
    std::string   instance;
    std::string   strategy;
    std::string   symbol;
    std::string   group = "A";
    // S20/S22 scheduler link. "global" binds the instance to the process-wide
    // trading schedule; an empty value is normalized to "global". Any other
    // value must be a profile declared in the engine config
    // (schedule_profiles) and is resolved fail-closed at startup.
    std::string   scheduler = "global";
    // Last persisted lifecycle state. Loading parameters does not start the
    // instance by itself; the launcher decides whether to restore this.
    std::string   state = "stopped";

    std::uint32_t fast_venue  = 0;
    std::uint32_t slow_venue  = 0;
    std::uint32_t legb_venue  = 0;
    std::uint32_t trade_venue = 0;
    std::vector<std::uint32_t> fast_venues;
    std::vector<std::uint32_t> signal_venues;

    std::int64_t  point_px               = 0;
    std::int64_t  min_gap_points         = 0;
    std::int64_t  max_spread_points      = 0;
    Lots          lot                    = 0;
    std::int64_t  exit_dev_points        = 5;
    std::string   exit_mode              = "tpsl";
    std::int64_t  combined_target_points = 30;
    std::int64_t  leg_tp_points          = 3000;
    std::int64_t  leg_sl_points          = 3000;
    double        pair_tp_money          = 0.0;
    double        pair_sl_money          = 0.0;

    int           signal_mode           = 1;
    double        commission_points     = 0.0;
    std::size_t   window                = 20;
    int           confirm_ticks         = 0;
    int           persist_prints        = 3;
    int           persist_window_ms     = 250;
    int           quote_max_age_ms      = 250;
    double        slippage_buffer_points = 5.0;
    double        lead_decay_points     = 10.0;
    std::int64_t  band_points           = 0;
    std::int64_t  min_div_points        = 0;
    double        imbalance_threshold   = 0.0;
    double        contract_size         = 100000.0;
    bool          microprice            = false;
    std::string   model_path;

    // A live rebuild swaps only the strategy object behind an existing engine.
    // Strategies that share a pair book / sibling handshake are not in this
    // set: cloning those would create a second order path on one pair.
    bool can_rebuild_live() const noexcept;

    // Strict parser for one flat JSON object.
    static bool parse_json(std::string_view text, InstancePreset& out,
                           std::string* error);
    std::string to_json() const;

    bool load_file(const std::string& path,
                   std::string* error = nullptr);
    bool save_file(const std::string& path,
                   std::string* error = nullptr) const;

    // Normalizes optional empties, then validates every field fail-closed.
    bool validate(std::string* error);
};

class StrategyInstance {
public:
    explicit StrategyInstance(InstancePreset preset) noexcept
        : preset_(std::move(preset)) {}

    const InstancePreset& preset() const noexcept { return preset_; }
    InstancePreset&       preset_mut() noexcept { return preset_; }
    const std::string&    name() const noexcept { return preset_.instance; }
    const std::string&    strategy() const noexcept { return preset_.strategy; }
    const std::string&    symbol() const noexcept { return preset_.symbol; }
    const std::string&    scheduler() const noexcept { return preset_.scheduler; }

    InstanceState state() const noexcept { return state_; }
    Nanos state_since_ns() const noexcept { return state_since_ns_; }
    Nanos started_ns() const noexcept { return started_ns_; }

    // false when the transition is invalid for the current state; the caller
    // logs the refusal. Starting from Paused is deliberately refused: a paused
    // tab resumes, a stopped tab starts.
    bool start(Nanos now) noexcept;
    bool pause(Nanos now) noexcept;
    bool resume(Nanos now) noexcept;
    bool stop(Nanos now) noexcept;

    const InstanceStats& stats() const noexcept { return stats_; }
    void set_stats(const InstanceStats& stats) noexcept { stats_ = stats; }

    const std::string& preset_path() const noexcept { return preset_path_; }
    void set_preset_path(std::string path) { preset_path_ = std::move(path); }

private:
    friend class StrategyInstanceRegistry;
    InstancePreset preset_;
    InstanceState state_ = InstanceState::Stopped;
    Nanos         state_since_ns_ = 0;
    Nanos         started_ns_ = 0;
    InstanceStats stats_{};
    std::string   preset_path_;
};

class StrategyInstanceRegistry {
public:
    StrategyInstanceRegistry() = default;
    StrategyInstanceRegistry(const StrategyInstanceRegistry&) = delete;
    StrategyInstanceRegistry& operator=(const StrategyInstanceRegistry&) = delete;

    StrategyInstance* add(InstancePreset preset, Nanos now,
                          std::string* error = nullptr);
    StrategyInstance* find(std::string_view name) noexcept;
    const StrategyInstance* find(std::string_view name) const noexcept;
    bool remove(std::string_view name) noexcept;

    // Copies every parameter of `source` into a fresh stopped tab. Stats are
    // reset; the source state is never inherited.
    StrategyInstance* clone(std::string_view source, std::string new_name,
                            Nanos now, std::string* error = nullptr);

    std::vector<StrategyInstance*>       instances() noexcept;
    std::vector<const StrategyInstance*> instances() const noexcept;
    std::vector<std::unique_ptr<StrategyInstance>>& entries() noexcept {
        return items_;
    }
    const std::vector<std::unique_ptr<StrategyInstance>>& entries() const noexcept {
        return items_;
    }
    std::size_t size() const noexcept { return items_.size(); }
    std::size_t count_state(InstanceState state) const noexcept;

private:
    std::vector<std::unique_ptr<StrategyInstance>> items_;
};

// True for a clean tab id ("EURUSD/A", "EURUSD/A-2", ...). Never accepts path
// separators other than the single group slash, control bytes or '..'.
bool instance_name_valid(std::string_view name) noexcept;
std::string instance_file_stem(std::string_view name);
std::string instance_preset_filename(std::string_view name);
std::string instance_preset_path(std::string_view dir,
                                 std::string_view name);

} // namespace hft
