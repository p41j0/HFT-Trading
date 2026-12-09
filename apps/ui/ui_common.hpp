#pragma once
// Shared UI tokens + helpers used by main_ui.cpp and connections_ui.cpp.
// Fase 0.5: remove the duplicated section_label and unify the neon-cyberpunk
// palette across both translation units. Inline constexpr keeps this header
// ODR-safe (C++17) and header-only (no new .cpp / build target).
#include <imgui.h>

namespace hft::ui::theme {

// Neon-cyberpunk palette (reference: deep indigo base, magenta/cyan neon).
inline constexpr ImU32 kBackground = IM_COL32(0x07, 0x05, 0x12, 255);
inline constexpr ImU32 kPrimary = IM_COL32(0x11, 0x0A, 0x22, 255);
inline constexpr ImU32 kSecondary = IM_COL32(0x1C, 0x11, 0x33, 255);
inline constexpr ImU32 kCard = IM_COL32(0x14, 0x0C, 0x26, 255);
inline constexpr ImU32 kMuted = IM_COL32(0x24, 0x18, 0x40, 255);
inline constexpr ImU32 kMutedFg = IM_COL32(0x9A, 0xA6, 0xC8, 255);
inline constexpr ImU32 kForeground = IM_COL32(0xEC, 0xF0, 0xFF, 255);
inline constexpr ImU32 kAccent = IM_COL32(0x21, 0xE6, 0xC1, 255);
inline constexpr ImU32 kMagenta = IM_COL32(0xFF, 0x3B, 0xD4, 255);
inline constexpr ImU32 kCyanGlow = IM_COL32(0x00, 0xE5, 0xFF, 255);
inline constexpr ImU32 kPositive = IM_COL32(0x33, 0xFF, 0xB0, 255);
inline constexpr ImU32 kNegative = IM_COL32(0xFF, 0x4D, 0x8D, 255);
inline constexpr ImU32 kWarn = IM_COL32(0xFF, 0xC8, 0x3A, 255);
inline constexpr ImU32 kInfo = IM_COL32(0x39, 0xC6, 0xFF, 255);
inline constexpr ImU32 kBorder = IM_COL32(0x3A, 0x2A, 0x66, 255);

// Section caption: one spacing + muted coloured label. Single implementation
// shared by both UI translation units (previously duplicated).
inline void section_label(const char* text, ImU32 fg = kMutedFg) {
    ImGui::Spacing();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(fg), "%s", text);
}

} // namespace hft::ui::theme
