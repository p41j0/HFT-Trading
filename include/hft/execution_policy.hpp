#pragma once
// S11: per-account execution policy carried on MT5 ORDER lines.
//
// The POLICY suffix is only emitted when a policy key is present in config
// (ExecutionPolicy::enabled) or an OrderRequest is explicitly marked.
// Orders from an unconfigured engine keep the original 6/8-field ORDER wire,
// so an older EA binary is unaffected.
//
// MT5 limitations enforced at load time (never silently ignored):
//   - exec_placed: MT5 always reports Expert; "manual" cannot be produced.
//   - exec_close_type: only "market" is implementable. A pending opposite
//     order opens a new position on a hedging account; it is not a close.
//   - exec_ignore_wrong_side: the engine only sends entries when flat, so a
//     wrong-side entry cannot occur; only 0/false is accepted.
#include "hft/execution.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace hft {

const char* fill_policy_name(FillPolicy p) noexcept;
bool parse_fill_policy(std::string_view text, FillPolicy& out) noexcept;

struct ExecutionPolicy {
    bool   enabled = false;
    std::uint32_t magic = 0;
    std::string   comment;
    FillPolicy    fill = FillPolicy::Auto;
    std::uint32_t deviation_points = 0;
    std::uint32_t pending_ttl_ms = 0;
    std::string   open_type = "market";
    double        open_offset_points = 0.0;
};

bool load_execution_policy(const std::string& raw, std::string_view prefix,
                           const ExecutionPolicy& base, ExecutionPolicy& out,
                           std::string* error);

void apply_execution_policy(const ExecutionPolicy& policy, OrderRequest& out);

bool execution_policy_valid(const ExecutionPolicy& policy,
                            std::string* error);

} // namespace hft
