#pragma once
// S22 live scheduler editor. Draws only; the engine owns the shared-memory
// edit ring and stays the final validator. Frozen bridge v2 / meta v1 and the
// S20 v1 schedule blob are not touched.

#include "hft/trading_schedule.hpp"
#include "hft/ui_bridge_v3.hpp"
#include "hft/ui_schedule.hpp"

namespace hft::ui {

void draw_schedule_editor(const UiScheduleBlobV2& blob, bool blob_ok,
                          const UiInstanceBlobV3* tabs, bool tabs_ok,
                          UiScheduleEditWriter* writer, bool can_edit,
                          Nanos now);

} // namespace hft::ui
