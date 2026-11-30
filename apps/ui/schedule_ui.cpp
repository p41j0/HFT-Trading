#include "schedule_ui.hpp"

#include "imgui.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace hft::ui {
namespace {

struct ScheduleDraft {
    int  loaded_profile = -1;
    bool enabled = false;
    bool close_all = false;
    int  zone = 0;
    char start[6] = "00:00";
    char end[6] = "00:00";
    bool days[7] = {true, true, true, true, true, false, false};
    char holidays[768] = {};
    int  link_tab = 0;
    int  link_profile = 0;
    char status[192] = {};
};

ScheduleDraft g_draft{};

std::uint32_t draft_days_mask(const ScheduleDraft& d) {
    std::uint32_t mask = 0;
    for (int i = 0; i < 7; ++i)
        if (d.days[i]) mask |= (1u << i);
    return mask;
}

bool parse_hm(const char* text, int& minute) {
    if (text == nullptr) return false;
    const std::size_t len = std::strlen(text);
    if (len != 5) return false;
    return schedule_parse_hhmm(std::string_view(text, len), minute);
}

void load_draft(ScheduleDraft& d,
                const UiScheduleProfileV2& profile, int index) {
    d.loaded_profile = index;
    d.enabled = profile.enabled != 0;
    d.close_all = profile.close_all != 0;
    d.zone = profile.zone;
    std::snprintf(d.start, sizeof(d.start), "%02d:%02d",
                  profile.start_min / 60, profile.start_min % 60);
    std::snprintf(d.end, sizeof(d.end), "%02d:%02d",
                  profile.end_min / 60, profile.end_min % 60);
    for (int i = 0; i < 7; ++i)
        d.days[i] = ((profile.days_mask >> i) & 1u) != 0;
    const std::string text = ui_schedule_holiday_text_format(
        profile.holidays, profile.holiday_count);
    std::snprintf(d.holidays, sizeof(d.holidays), "%s", text.c_str());
    d.status[0] = '\0';
}

} // namespace

void draw_schedule_editor(const UiScheduleBlobV2& blob, bool blob_ok,
                          const UiInstanceBlobV3* tabs, bool tabs_ok,
                          UiScheduleEditWriter* writer, bool can_edit,
                          Nanos now) {
    ImGui::Spacing();
    ImGui::TextDisabled("LIVE SCHEDULER EDITOR - PROCESS-MEMORY ONLY");
    ImGui::Separator();
    if (!blob_ok || blob.profile_count <= 0) {
        ImGui::TextDisabled(
            "Engine does not publish hft_ui_schedule_v2 yet; the profile "
            "editor is off. The v1 diagnostics above stay valid.");
        return;
    }
    ScheduleDraft& d = g_draft;
    int count = blob.profile_count;
    if (count > static_cast<int>(kUiScheduleMaxProfiles))
        count = static_cast<int>(kUiScheduleMaxProfiles);
    int selected = d.loaded_profile;
    if (selected < 0 || selected >= count) selected = 0;

    char preview[32];
    std::snprintf(preview, sizeof(preview), "%s",
                  blob.profiles[selected].name);
    ImGui::SetNextItemWidth(200);
    if (ImGui::BeginCombo("Profile##schedule_editor", preview)) {
        for (int i = 0; i < count; ++i) {
            const bool active = (i == selected);
            char item[64];
            std::snprintf(item, sizeof(item), "%s (%s, %d tabs)",
                          blob.profiles[i].name,
                          schedule_state_text(
                              static_cast<ScheduleState>(
                                  blob.profiles[i].state)),
                          blob.profiles[i].instance_count);
            if (ImGui::Selectable(item, active)) {
                selected = i;
                load_draft(d, blob.profiles[i], i);
            }
        }
        ImGui::EndCombo();
    }
    if (d.loaded_profile != selected)
        load_draft(d, blob.profiles[selected], selected);
    ImGui::SameLine();
    if (ImGui::Button("Reload##schedule_draft", ImVec2(80, 22)))
        load_draft(d, blob.profiles[selected], selected);
    ImGui::SameLine();
    const UiScheduleProfileV2& current = blob.profiles[selected];
    char nextbuf[32] = "-";
    if (current.next_change_ns > 0 &&
        static_cast<Nanos>(current.next_change_ns) > now) {
        const std::uint64_t delta =
            static_cast<std::uint64_t>(
                static_cast<Nanos>(current.next_change_ns) - now) /
            1000000000ULL;
        std::snprintf(nextbuf, sizeof(nextbuf), "%llus",
                      static_cast<unsigned long long>(delta));
    }
    ImGui::TextDisabled("engine %s | next %s | zone %s",
                        schedule_state_text(
                            static_cast<ScheduleState>(current.state)),
                        nextbuf,
                        schedule_zone_text(
                            static_cast<ScheduleZone>(current.zone)));

    ImGui::Checkbox("New entries enabled##schedule_editor",
                    &d.enabled);
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::Checkbox("Close All on block##schedule_editor",
                    &d.close_all);
    ImGui::SetNextItemWidth(70);
    ImGui::InputText("Start HH:MM##schedule_editor", d.start,
                     sizeof(d.start));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ImGui::InputText("End HH:MM##schedule_editor", d.end,
                     sizeof(d.end));
    ImGui::SameLine();
    ImGui::TextDisabled("local wall clock");

    static const char* kZoneLabels[] = {"UTC",
                                        "America/New_York",
                                        "Europe/London"};
    if (d.zone < 0 || d.zone > 2) d.zone = 0;
    ImGui::SetNextItemWidth(220);
    ImGui::Combo("Timezone##schedule_editor", &d.zone, kZoneLabels,
                 IM_ARRAYSIZE(kZoneLabels));
    ImGui::SameLine();
    ImGui::TextDisabled("DST is automatic");

    ImGui::TextDisabled("Days");
    static const char* kDayLabels[7] = {"Mon", "Tue", "Wed", "Thu",
                                      "Fri", "Sat", "Sun"};
    for (int i = 0; i < 7; ++i) {
        if (i != 0) ImGui::SameLine();
        char label[24];
        std::snprintf(label, sizeof(label), "%s##schedule_day%d",
                      kDayLabels[i], i);
        ImGui::Checkbox(label, &d.days[i]);
    }
    ImGui::TextDisabled(
        "Holidays: YYYY-MM-DD one-off or MM-DD every year");
    ImGui::InputTextMultiline("##schedule_holidays", d.holidays,
                              sizeof(d.holidays), ImVec2(-1, 64));

    const bool can_apply =
        can_edit && writer != nullptr && writer->valid();
    if (!can_apply) ImGui::BeginDisabled();
    if (ImGui::Button("APPLY LIVE WINDOW", ImVec2(180, 28))) {
        int start_min = 0;
        int end_min = 0;
        std::int32_t holidays[kUiScheduleHolidayCap]{};
        std::uint32_t holiday_count = 0;
        bool ok = parse_hm(d.start, start_min) &&
                  parse_hm(d.end, end_min);
        if (ok) {
            holiday_count = ui_schedule_holiday_text_parse(
                d.holidays, holidays, kUiScheduleHolidayCap);
            ok = holiday_count <= kUiScheduleHolidayCap;
        }
        const std::uint32_t days = draft_days_mask(d);
        if (!ok) {
            std::snprintf(d.status, sizeof(d.status),
                          "rejected: HH:MM window or holiday date");
        } else if (days == 0) {
            std::snprintf(d.status, sizeof(d.status),
                          "rejected: select at least one day");
        } else if (d.zone < 0 || d.zone > 2) {
            std::snprintf(d.status, sizeof(d.status),
                          "rejected: timezone");
        } else {
            UiScheduleEditCmd cmd{};
            cmd.kind = UiScheduleEditApplyProfile;
            cmd.enabled = d.enabled ? 1 : 0;
            cmd.close_all = d.close_all ? 1 : 0;
            cmd.start_min = start_min;
            cmd.end_min = end_min;
            cmd.days_mask = days;
            cmd.zone = d.zone;
            cmd.holiday_count = holiday_count;
            for (std::uint32_t i = 0; i < holiday_count; ++i)
                cmd.holidays[i] = holidays[i];
            std::snprintf(cmd.profile, sizeof(cmd.profile), "%s",
                          blob.profiles[selected].name);
            writer->push(cmd);
            std::snprintf(d.status, sizeof(d.status),
                          "queued %s - v2 reflects within ~1 s",
                          blob.profiles[selected].name);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("RELOAD", ImVec2(90, 28)))
        load_draft(d, blob.profiles[selected], selected);
    if (!can_apply) ImGui::EndDisabled();
    if (!can_edit)
        ImGui::TextDisabled(
            "Observer / read-only UI: edits cannot be sent.");
    if (d.status[0] != '\0') {
        ImGui::TextWrapped("%s", d.status);
        ImGui::TextDisabled(
            "Live overrides are not written to config files; a link may "
            "update the tab's existing preset file when preset autosave is on.");
    }

    ImGui::Spacing();
    ImGui::TextDisabled("PER-PROCESSOR LINK");
    if (!tabs_ok || tabs == nullptr || tabs->instance_count <= 0) {
        ImGui::TextDisabled(
            "v3 tab snapshot unavailable; links cannot be changed here.");
        return;
    }
    int tab_count = tabs->instance_count;
    if (tab_count > static_cast<int>(kUiV3MaxInstances))
        tab_count = static_cast<int>(kUiV3MaxInstances);
    if (d.link_tab >= tab_count) d.link_tab = 0;
    if (d.link_profile >= count) d.link_profile = 0;
    ImGui::SetNextItemWidth(190);
    if (ImGui::BeginCombo("Tab##schedule_link",
                          tabs->instances[d.link_tab].name)) {
        for (int i = 0; i < tab_count; ++i) {
            const bool active = (i == d.link_tab);
            if (ImGui::Selectable(tabs->instances[i].name, active))
                d.link_tab = i;
            if (active) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("now %s",
                        schedule_state_text(static_cast<ScheduleState>(
                            tabs->instances[d.link_tab].schedule_state)));
    ImGui::SetNextItemWidth(190);
    if (ImGui::BeginCombo("Link##schedule_link",
                          blob.profiles[d.link_profile].name)) {
        for (int i = 0; i < count; ++i) {
            const bool active = (i == d.link_profile);
            if (ImGui::Selectable(blob.profiles[i].name, active))
                d.link_profile = i;
            if (active) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    const bool can_link =
        can_edit && writer != nullptr && writer->valid();
    if (!can_link) ImGui::BeginDisabled();
    if (ImGui::Button("ASSIGN LINK", ImVec2(140, 26))) {
        UiScheduleEditCmd cmd{};
        cmd.kind = UiScheduleEditAssignInstance;
        std::snprintf(cmd.profile, sizeof(cmd.profile), "%s",
                      blob.profiles[d.link_profile].name);
        std::snprintf(cmd.instance, sizeof(cmd.instance), "%s",
                      tabs->instances[d.link_tab].name);
        writer->push(cmd);
        std::snprintf(d.status, sizeof(d.status),
                      "queued link %s -> %s",
                      tabs->instances[d.link_tab].name,
                      blob.profiles[d.link_profile].name);
    }
    if (!can_link) ImGui::EndDisabled();
}

} // namespace hft::ui
