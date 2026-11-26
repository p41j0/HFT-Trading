// hft_ui — desktop observer + control surface for the hft-platform engine.
//
// Design contract (prompt westernpips-hft-desktop-ui-ux.md + docs/ui.md):
//  - Dear ImGui + Win32/DX11, C++20. The trading engine runs in its OWN
//    process and is never blocked by the UI: engine state reaches this
//    process through a shared-memory seqlock snapshot (UiSnapshot, ~100 ms)
//    and an audit-event ring — both read-only here.
//  - Frame loop capped ~60 fps; no heap allocations in steady state.
//  - Prices/lots shown from engine integers (fixed-point fidelity).
//  - Status conveyed by color AND text AND shape; charts pause/resume;
//    visible keyboard focus; reduced motion (no pulse animation).

#include <d3d11.h>
#include <tchar.h>
#include <windows.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_stdlib.h>

#include "hft/ui_bridge.hpp"
#include "hft/ui_meta.hpp"
#include "hft/connections.hpp"
#include "hft/types.hpp" // Lots/Px + now_ns + lots/px formatting (hft_core)

#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

// ----------------------------------------------------------------------------
// DX11 boilerplate (imgui example_win32_directx11)
// ----------------------------------------------------------------------------
static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static IDXGISwapChain* g_pSwapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg,
                                                             WPARAM wParam,
                                                             LPARAM lParam);

namespace {
bool g_app_done = false;
} // namespace

static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
        case WM_SIZE:
            if (g_pd3dDevice != nullptr && wParam != SIZE_MINIMIZED) {
                CleanupRenderTarget();
                g_pSwapChain->ResizeBuffers(0, LOWORD(lParam), HIWORD(lParam),
                                            DXGI_FORMAT_UNKNOWN, 0);
                CreateRenderTarget();
            }
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.OutputWindow = hWnd;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    sd.Flags = 0;
    UINT flags = D3D11_CREATE_DEVICE_DEBUG;
    D3D_FEATURE_LEVEL fl{};
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,
                                        D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2,
        D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &fl,
        &g_pd3dDeviceContext);
    if (FAILED(hr)) { // debug layer may be absent — retry without
        flags &= ~D3D11_CREATE_DEVICE_DEBUG;
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2,
            D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &fl,
            &g_pd3dDeviceContext);
        if (FAILED(hr)) return false;
    }
    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain != nullptr) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext != nullptr) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice != nullptr) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

void CreateRenderTarget() {
    ID3D11Texture2D* back = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back != nullptr) {
        g_pd3dDevice->CreateRenderTargetView(back, nullptr, &g_mainRenderTargetView);
        back->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView != nullptr) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

// ----------------------------------------------------------------------------
// OLED token palette (prompt table — single source of truth)
// ----------------------------------------------------------------------------
namespace {
constexpr ImU32 kColBackground = IM_COL32(0x02, 0x06, 0x17, 255);
constexpr ImU32 kColPrimary = IM_COL32(0x0F, 0x17, 0x2A, 255);
constexpr ImU32 kColSecondary = IM_COL32(0x1E, 0x29, 0x3B, 255);
constexpr ImU32 kColCard = IM_COL32(0x0E, 0x12, 0x23, 255);
constexpr ImU32 kColMuted = IM_COL32(0x1A, 0x1E, 0x2F, 255);
constexpr ImU32 kColMutedFg = IM_COL32(0x94, 0xA3, 0xB8, 255);
constexpr ImU32 kColForeground = IM_COL32(0xF8, 0xFA, 0xFC, 255);
constexpr ImU32 kColAccent = IM_COL32(0x22, 0xC5, 0x5E, 255);
constexpr ImU32 kColDestructive = IM_COL32(0xEF, 0x44, 0x44, 255);
constexpr ImU32 kColBorder = IM_COL32(0x33, 0x41, 0x55, 255);
constexpr ImU32 kColWarn = IM_COL32(0xE6, 0xB8, 0x00, 255);
constexpr ImU32 kColPositive = IM_COL32(0x22, 0xC5, 0x5E, 255);
constexpr ImU32 kColNegative = IM_COL32(0xF8, 0x71, 0x71, 255);
constexpr ImU32 kColInfo = IM_COL32(0x38, 0xBD, 0xF8, 255);
constexpr ImU32 kColWarnFg = IM_COL32(0xF5, 0x9E, 0x0B, 255);
constexpr ImU32 kColIdle = IM_COL32(0x64, 0x74, 0x8B, 255);
constexpr ImU32 kColDangerSolid = IM_COL32(0xDC, 0x26, 0x26, 255);
constexpr ImU32 kColDangerHover = IM_COL32(0xB9, 0x1C, 0x1C, 255);
constexpr const char* kUiBuild = __DATE__ " " __TIME__;

constexpr float kRowHeight = 26.0f;
constexpr std::size_t kLatencyRing = 600; // 100 ms snapshots = 60 s window

ImFont* g_font_mono = nullptr;  // numerics, timestamps
ImFont* g_font_label = nullptr; // labels, buttons, prose

void apply_oled_theme() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 0.0f;
    st.FrameRounding = 4.0f;
    st.GrabRounding = 4.0f;
    st.ScrollbarRounding = 4.0f;
    st.TabRounding = 4.0f;
    st.WindowBorderSize = 1.0f;
    st.ChildBorderSize = 1.0f;
    st.FrameBorderSize = 0.0f;
    st.WindowPadding = ImVec2(10, 8);
    st.FramePadding = ImVec2(8, 5);
    st.ItemSpacing = ImVec2(8, 8); // 8px+ spacing per UX bar
    st.ScrollbarSize = 14.0f;
    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg] = ImGui::ColorConvertU32ToFloat4(kColBackground);
    c[ImGuiCol_ChildBg] = ImGui::ColorConvertU32ToFloat4(kColCard);
    c[ImGuiCol_PopupBg] = ImGui::ColorConvertU32ToFloat4(kColPrimary);
    c[ImGuiCol_Border] = ImGui::ColorConvertU32ToFloat4(kColBorder);
    c[ImGuiCol_FrameBg] = ImGui::ColorConvertU32ToFloat4(kColMuted);
    c[ImGuiCol_FrameBgHovered] = ImGui::ColorConvertU32ToFloat4(kColSecondary);
    c[ImGuiCol_FrameBgActive] = ImGui::ColorConvertU32ToFloat4(kColSecondary);
    c[ImGuiCol_TitleBg] = ImGui::ColorConvertU32ToFloat4(kColPrimary);
    c[ImGuiCol_TitleBgActive] = ImGui::ColorConvertU32ToFloat4(kColPrimary);
    c[ImGuiCol_MenuBarBg] = ImGui::ColorConvertU32ToFloat4(kColPrimary);
    c[ImGuiCol_Header] = ImGui::ColorConvertU32ToFloat4(kColSecondary);
    c[ImGuiCol_HeaderHovered] = ImGui::ColorConvertU32ToFloat4(kColMuted);
    c[ImGuiCol_HeaderActive] = ImGui::ColorConvertU32ToFloat4(kColMuted);
    c[ImGuiCol_Button] = ImGui::ColorConvertU32ToFloat4(kColSecondary);
    c[ImGuiCol_ButtonHovered] = ImGui::ColorConvertU32ToFloat4(kColMuted);
    c[ImGuiCol_ButtonActive] = ImGui::ColorConvertU32ToFloat4(kColMuted);
    c[ImGuiCol_Text] = ImGui::ColorConvertU32ToFloat4(kColForeground);
    c[ImGuiCol_TextDisabled] = ImGui::ColorConvertU32ToFloat4(kColMutedFg);
    c[ImGuiCol_CheckMark] = ImGui::ColorConvertU32ToFloat4(kColAccent);
    c[ImGuiCol_SliderGrab] = ImGui::ColorConvertU32ToFloat4(kColAccent);
    c[ImGuiCol_SliderGrabActive] = ImGui::ColorConvertU32ToFloat4(kColAccent);
    c[ImGuiCol_ScrollbarBg] = ImGui::ColorConvertU32ToFloat4(kColPrimary);
    c[ImGuiCol_ScrollbarGrab] = ImGui::ColorConvertU32ToFloat4(kColBorder);
    c[ImGuiCol_ScrollbarGrabHovered] = ImGui::ColorConvertU32ToFloat4(kColMutedFg);
    c[ImGuiCol_Tab] = ImGui::ColorConvertU32ToFloat4(kColSecondary);
    c[ImGuiCol_TabSelected] = ImGui::ColorConvertU32ToFloat4(kColMuted);
    c[ImGuiCol_TabHovered] = ImGui::ColorConvertU32ToFloat4(kColMuted);
    // keyboard focus ring: 2px white outline (prompt: ring/focus #FFFFFF)
    c[ImGuiCol_NavCursor] = ImGui::ColorConvertU32ToFloat4(kColForeground);
    c[ImGuiCol_NavWindowingHighlight] = ImVec4(1.0f, 1.0f, 1.0f, 0.70f);
    st.TouchExtraPadding = ImVec2(0, 0);
}

// status pill: color + text + shape (never color alone)
void status_pill(bool ok, const char* ok_text, const char* bad_text) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImU32 col = ok ? kColAccent : kColDestructive;
    const float mid = ImGui::GetTextLineHeight() * 0.5f;
    dl->AddCircleFilled(ImVec2(p.x + 7, p.y + mid), 5.0f, col);
    dl->AddCircle(ImVec2(p.x + 7, p.y + mid), 7.0f, col); // shape: ring
    ImGui::SetCursorScreenPos(ImVec2(p.x + 20, p.y));
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextUnformatted(ok ? ok_text : bad_text);
    ImGui::PopStyleColor();
}

void format_utc(std::uint64_t ns, char* out, std::size_t out_len) {
    const std::time_t secs = static_cast<std::time_t>(ns / 1000000000ULL);
    std::tm tmv{};
    gmtime_s(&tmv, &secs);
    std::snprintf(out, out_len, "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
                  tmv.tm_min, tmv.tm_sec);
}

// ----------------------------------------------------------------------------
// UI-P0 formatting / semantic helpers
// ----------------------------------------------------------------------------
std::string fmt_px(std::int64_t px, int digits) {
    if (px == 0) return "-";
    if (digits < 0) digits = 0;
    if (digits > 8) digits = 8;
    static const std::uint64_t scale[9] = {1ULL, 10ULL, 100ULL, 1000ULL,
        10000ULL, 100000ULL, 1000000ULL, 10000000ULL, 100000000ULL};
    const bool neg = px < 0;
    const std::uint64_t v =
        neg ? static_cast<std::uint64_t>(-px) : static_cast<std::uint64_t>(px);
    const std::uint64_t div = 100000000ULL / scale[digits];
    const std::uint64_t whole = v / 100000000ULL;
    const std::uint64_t frac = (v % 100000000ULL) / div;
    char b[64];
    if (digits == 0)
        std::snprintf(b, sizeof(b), "%s%llu", neg ? "-" : "",
                      static_cast<unsigned long long>(whole));
    else
        std::snprintf(b, sizeof(b), "%s%llu.%0*llu", neg ? "-" : "",
                      static_cast<unsigned long long>(whole), digits,
                      static_cast<unsigned long long>(frac));
    return b;
}

std::string fmt_age_ms(std::int64_t ms) {
    if (ms < 0) return "-";
    char b[48];
    if (ms < 1000)
        std::snprintf(b, sizeof(b), "%lldms", static_cast<long long>(ms));
    else if (ms < 60000)
        std::snprintf(b, sizeof(b), "%.1fs", static_cast<double>(ms) / 1000.0);
    else
        std::snprintf(b, sizeof(b), "%lldm%02llds",
                      static_cast<long long>(ms / 60000),
                      static_cast<long long>((ms / 1000) % 60));
    return b;
}

std::string fmt_age_ns(std::uint64_t now_ns, std::int64_t then_ns) {
    if (then_ns <= 0 || now_ns < static_cast<std::uint64_t>(then_ns)) return "-";
    const std::uint64_t age = now_ns - static_cast<std::uint64_t>(then_ns);
    return fmt_age_ms(static_cast<std::int64_t>(age / 1000000ULL));
}

std::string fmt_uptime_ns(std::uint64_t ns) {
    const std::uint64_t s = ns / 1000000000ULL;
    const std::uint64_t d = s / 86400ULL;
    const std::uint64_t h = (s % 86400ULL) / 3600ULL;
    const std::uint64_t m = (s % 3600ULL) / 60ULL;
    const std::uint64_t sec = s % 60ULL;
    char b[64];
    if (d > 0)
        std::snprintf(b, sizeof(b), "%llud %02llu:%02llu:%02llu",
                      static_cast<unsigned long long>(d),
                      static_cast<unsigned long long>(h),
                      static_cast<unsigned long long>(m),
                      static_cast<unsigned long long>(sec));
    else
        std::snprintf(b, sizeof(b), "%02llu:%02llu:%02llu",
                      static_cast<unsigned long long>(h),
                      static_cast<unsigned long long>(m),
                      static_cast<unsigned long long>(sec));
    return b;
}

std::string fmt_tps(std::int32_t tps_x10) {
    char b[32];
    if (tps_x10 % 10 == 0)
        std::snprintf(b, sizeof(b), "%d", tps_x10 / 10);
    else
        std::snprintf(b, sizeof(b), "%.1f", static_cast<double>(tps_x10) / 10.0);
    return b;
}

std::int64_t feed_age_ms(const hft::UiFeedMeta& f, std::uint64_t now_ns) {
    if (f.last_tick_ns <= 0 ||
        now_ns < static_cast<std::uint64_t>(f.last_tick_ns))
        return -1;
    return static_cast<std::int64_t>(
        (now_ns - static_cast<std::uint64_t>(f.last_tick_ns)) / 1000000ULL);
}

// 0 = never, 1 = stale, 2 = fresh
int feed_state_code(const hft::UiFeedMeta& f, std::uint64_t now_ns,
                    std::int32_t stale_ms) {
    const std::int64_t age = feed_age_ms(f, now_ns);
    if (age < 0) return 0;
    if (stale_ms > 0 && age > static_cast<std::int64_t>(stale_ms)) return 1;
    return 2;
}

const char* feed_state_text(int code) {
    return code == 2 ? "FRESH" : (code == 1 ? "STALE" : "NEVER");
}

ImU32 feed_state_color(int code) {
    return code == 2 ? kColPositive : (code == 1 ? kColWarnFg : kColIdle);
}

ImU32 env_color(const char* env) {
    if (env == nullptr) return kColIdle;
    const std::string e(env);
    if (e == "LIVE") return kColNegative;
    if (e == "DEMO") return kColWarnFg;
    if (e == "REPLAY") return kColInfo;
    return kColMutedFg;
}

ImU32 pnl_color(std::int64_t cents) {
    return cents > 0 ? kColPositive : (cents < 0 ? kColNegative : kColMutedFg);
}

// Shared memory is untrusted input: clamp the engine count and force every
// char array to terminate so a stale/foreign mapping can never overrun a row
// or make TextUnformatted() read past the blob.
void sanitize_meta(hft::UiMetaBlob& m) {
    if (m.engine_count > hft::kUiMetaMaxEngines)
        m.engine_count = static_cast<std::uint32_t>(hft::kUiMetaMaxEngines);
    const auto fence = [](char* b, std::size_t n) {
        if (n > 0) b[n - 1] = '\0';
    };
    fence(m.build, sizeof(m.build));
    fence(m.mode, sizeof(m.mode));
    fence(m.env, sizeof(m.env));
    fence(m.account, sizeof(m.account));
    fence(m.host, sizeof(m.host));
    for (std::uint32_t i = 0; i < m.engine_count; ++i) {
        auto& e = m.engines[i];
        fence(e.name, sizeof(e.name));
        fence(e.symbol, sizeof(e.symbol));
        fence(e.strategy, sizeof(e.strategy));
        fence(e.fast.source, sizeof(e.fast.source));
        fence(e.slow.source, sizeof(e.slow.source));
    }
}

void text_colored(ImU32 col, const char* fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(col), "%s", b);
}

void right_text(const char* fmt, ...) {
    char b[192];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float tw = ImGui::CalcTextSize(b).x;
    if (avail > tw + 6.0f)
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - tw - 6.0f);
    ImGui::TextUnformatted(b);
}

void section_label(const char* text) {
    ImGui::Spacing();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColMutedFg), "%s", text);
}

bool contains_ci(const char* hay, const char* needle) {
    if (needle == nullptr || needle[0] == '\0') return true;
    if (hay == nullptr) return false;
    const std::size_t n = std::strlen(needle);
    for (const char* p = hay; p[0] != '\0'; ++p) {
        std::size_t i = 0;
        while (i < n && p[i] != '\0' &&
               std::tolower(static_cast<unsigned char>(p[i])) ==
                   std::tolower(static_cast<unsigned char>(needle[i])))
            ++i;
        if (i == n) return true;
    }
    return false;
}

std::string fmt_lots(std::int64_t micro) {
    return hft::lots_to_string(static_cast<hft::Lots>(micro)) + " lot";
}

std::string fmt_money_cents(std::int64_t cents) {
    const bool neg = cents < 0;
    const std::uint64_t a =
        static_cast<std::uint64_t>(neg ? -cents : cents);
    char b[48];
    std::snprintf(b, sizeof(b), "%s$%llu.%02llu",
                  cents > 0 ? "+" : (neg ? "-" : ""),
                  static_cast<unsigned long long>(a / 100),
                  static_cast<unsigned long long>(a % 100));
    return b;
}

void draw_feeds_table(const hft::UiEngineMeta& e, std::uint64_t now_ns,
                      std::int32_t stale_ms, const char* table_id) {
    if (!ImGui::BeginTable(table_id, 8,
                           ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                               ImGuiTableFlags_SizingFixedFit)) {
        return;
    }
    ImGui::TableSetupColumn("feed", ImGuiTableColumnFlags_WidthFixed, 46.0f);
    ImGui::TableSetupColumn("source", ImGuiTableColumnFlags_WidthFixed, 150.0f);
    ImGui::TableSetupColumn("bid", ImGuiTableColumnFlags_WidthFixed, 90.0f);
    ImGui::TableSetupColumn("ask", ImGuiTableColumnFlags_WidthFixed, 90.0f);
    ImGui::TableSetupColumn("sprd", ImGuiTableColumnFlags_WidthFixed, 55.0f);
    ImGui::TableSetupColumn("age", ImGuiTableColumnFlags_WidthFixed, 70.0f);
    ImGui::TableSetupColumn("tps", ImGuiTableColumnFlags_WidthFixed, 55.0f);
    ImGui::TableSetupColumn("state", ImGuiTableColumnFlags_WidthFixed, 90.0f);
    ImGui::TableHeadersRow();
    const hft::UiFeedMeta* feeds[2] = {&e.fast, &e.slow};
    for (int r = 0; r < 2; ++r) {
        const auto& f = *feeds[r];
        ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(r == 0 ? (e.kind == 2 ? "LEG A" : "FAST")
                                     : (e.kind == 2 ? "LEG B" : "SLOW"));
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(f.source[0] ? f.source : "-");
        if (g_font_mono != nullptr) ImGui::PushFont(g_font_mono);
        ImGui::TableNextColumn();
        right_text("%s", fmt_px(f.bid_px, f.price_digits).c_str());
        ImGui::TableNextColumn();
        right_text("%s", fmt_px(f.ask_px, f.price_digits).c_str());
        ImGui::TableNextColumn();
        right_text("%d", f.spread_pts);
        ImGui::TableNextColumn();
        right_text("%s", fmt_age_ns(now_ns, f.last_tick_ns).c_str());
        ImGui::TableNextColumn();
        const std::int64_t age_ms = feed_age_ms(f, now_ns);
        right_text("%s", age_ms >= 0 && age_ms <= 1000
                            ? fmt_tps(f.tps_x10).c_str()
                            : "-");
        if (g_font_mono != nullptr) ImGui::PopFont();
        ImGui::TableNextColumn();
        const int sc = feed_state_code(f, now_ns, stale_ms);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(feed_state_color(sc)),
                           "%s", feed_state_text(sc));
    }
    ImGui::EndTable();
}

struct AlertItem {
    ImU32 col = kColMutedFg;
    char  text[112] = {};
};

void alert_add(AlertItem* a, int& n, int cap, ImU32 col, const char* fmt, ...) {
    if (n >= cap) return;
    a[n].col = col;
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(a[n].text, sizeof(a[n].text), fmt, ap);
    va_end(ap);
    ++n;
}

void draw_alert_bar(const hft::UiMetaBlob& m, bool meta_ok, bool has_meta,
                    bool engine_live, bool observer, double bridge_age_ms,
                    std::uint64_t now_ns) {
    AlertItem a[3];
    int n = 0;
    if (observer)
        alert_add(a, n, 3, kColWarnFg,
                  "OBSERVER: another hft_ui owns the command ring");
    if (!engine_live)
        alert_add(a, n, 3, kColNegative,
                  bridge_age_ms >= 0.0
                      ? "ENGINE STALE: no snapshot for %.0fms"
                      : "ENGINE STALE: no snapshot yet",
                  bridge_age_ms);
    else if (!has_meta)
        alert_add(a, n, 3, kColMutedFg,
                  "META OFF: relaunch hft_mvp for diagnostics");
    else if (!meta_ok)
        alert_add(a, n, 3, kColWarnFg, "UI META STALE: engine metadata stopped");
    else {
        if (!m.entries_enabled)
            alert_add(a, n, 3, kColWarnFg,
                      "ENTRIES GATED: cooldown/recovery/clock");
        else if (m.entries_paused)
            alert_add(a, n, 3, kColWarnFg, "ENTRIES PAUSED by operator");
        for (std::uint32_t i = 0; i < m.engine_count && n < 3; ++i) {
            const auto& e = m.engines[i];
            if (e.exec_blocked)
                alert_add(a, n, 3, kColNegative,
                          "EXECUTION CONTROL: %s paused", e.name);
            if (e.slip_blocked)
                alert_add(a, n, 3, kColNegative,
                          "SLIPPAGE CONTROL: %s paused", e.name);
        }
        if (m.engine_count > 0 && n < 3) {
            const auto& e = m.engines[0];
            if (feed_state_code(e.fast, now_ns, m.stale_ms) == 1)
                alert_add(a, n, 3, kColNegative, "FAST FEED STALE: %s", e.name);
            else if (feed_state_code(e.slow, now_ns, m.stale_ms) == 1)
                alert_add(a, n, 3, kColWarnFg, "SLOW FEED STALE: %s", e.name);
        }
        if (n < 3 && m.clock_breached)
            alert_add(a, n, 3, kColWarnFg, "CLOCK DRIFT: %dms",
                      m.clock_offset_ms);
    }
    if (n == 0)
        alert_add(a, n, 3, kColPositive, "ALL SYSTEMS NOMINAL");

    ImGui::BeginChild("alerts", ImVec2(0, 30), ImGuiChildFlags_Borders);
    ImGui::SetCursorPosY(6);
    for (int i = 0; i < n; ++i) {
        if (i > 0) ImGui::SameLine(0, 18);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(a[i].col), "%s",
                           a[i].text);
    }
    ImGui::EndChild();
}

struct LatencyRing {
    float avg_ms[kLatencyRing] = {};
    float max_ms[kLatencyRing] = {};
    int count = 0;
    int head = 0;
    bool paused = false;
    float zoom = 1.0f; // wheel zoom, 0.25x..8x

    void push(float avg, float mx) {
        if (paused) return;
        avg_ms[head] = avg;
        max_ms[head] = mx;
        head = (head + 1) % static_cast<int>(kLatencyRing);
        if (count < static_cast<int>(kLatencyRing)) ++count;
    }
    void reset() { count = 0; head = 0; }
};
LatencyRing g_latency;

struct SysStats {
    double cpu_pct = 0.0;
    double mem_pct = 0.0;
    double disk_pct = 0.0;
    std::chrono::steady_clock::time_point last_sample{};
    ULONGLONG last_idle = 0, last_kern = 0, last_usr = 0;
};
SysStats g_sys;

void sample_sys_stats(SysStats& s) {
    const auto now = std::chrono::steady_clock::now();
    if (now - s.last_sample < std::chrono::seconds(1)) return; // >=1s cadence
    s.last_sample = now;
    FILETIME idle_t, kern_t, usr_t;
    if (GetSystemTimes(&idle_t, &kern_t, &usr_t)) {
        const auto to_u64 = [](const FILETIME& f) {
            ULARGE_INTEGER u;
            u.LowPart = f.dwLowDateTime;
            u.HighPart = f.dwHighDateTime;
            return u.QuadPart;
        };
        const ULONGLONG idle = to_u64(idle_t);
        const ULONGLONG kern = to_u64(kern_t);
        const ULONGLONG usr = to_u64(usr_t);
        if (s.last_kern != 0) {
            const ULONGLONG total = (kern - s.last_kern) + (usr - s.last_usr);
            const ULONGLONG idled = idle - s.last_idle;
            const ULONGLONG busy = total > idled ? total - idled : 0;
            if (total > 0)
                s.cpu_pct =
                    100.0 * static_cast<double>(busy) / static_cast<double>(total);
        }
        s.last_idle = idle;
        s.last_kern = kern;
        s.last_usr = usr;
    }
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    if (GlobalMemoryStatusEx(&m)) s.mem_pct = m.dwMemoryLoad;
    ULARGE_INTEGER free_b{};
    ULARGE_INTEGER total_b{};
    if (GetDiskFreeSpaceExW(L"C:\\", &free_b, &total_b, nullptr) &&
        total_b.QuadPart > 0) {
        s.disk_pct = 100.0 * static_cast<double>(total_b.QuadPart -
                                                free_b.QuadPart) /
                     static_cast<double>(total_b.QuadPart);
    }
}

// decimated min/max-per-column streaming chart with pause/zoom/reset; the
// current value and trend are ALWAYS shown as text; target line = dashed
void latency_chart(const LatencyRing& r, float width, float height,
                   float target_ms) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), kColCard);
    dl->AddRect(p, ImVec2(p.x + width, p.y + height), kColBorder);
    if (r.count > 1) {
        float peak = target_ms * 2.0f;
        for (int i = 0; i < r.count; ++i) peak = peak > r.max_ms[i] ? peak : r.max_ms[i];
        const float scale = (height - 10.0f) / (peak > 1.0f ? peak : 1.0f);
        const int cols = static_cast<int>(width);
        for (int c = 0; c < cols; ++c) {
            const int s0 = c * r.count / cols;
            const int s1 = (c + 1) * r.count / cols;
            if (s1 <= s0) continue;
            float lo = r.avg_ms[s0], hi = r.max_ms[s0];
            for (int i = s0 + 1; i < s1; ++i) {
                lo = lo < r.avg_ms[i] ? lo : r.avg_ms[i];
                hi = hi > r.max_ms[i] ? hi : r.max_ms[i];
            }
            const float x = p.x + static_cast<float>(c) + 0.5f;
            dl->AddLine(ImVec2(x, p.y + height - lo * scale),
                        ImVec2(x, p.y + height - hi * scale), kColAccent, 2.0f);
        }
        const float ty = p.y + height - target_ms * scale;
        for (float x = p.x + 2; x < p.x + width; x += 10.0f)
            dl->AddLine(ImVec2(x, ty), ImVec2(x + 5.0f, ty), kColWarn, 1.0f);
        if (g_font_label != nullptr) ImGui::PushFont(g_font_label);
        dl->AddText(ImVec2(p.x + 8, ty - ImGui::GetTextLineHeight() - 2), kColWarn,
                    "combined target");
        if (g_font_label != nullptr) ImGui::PopFont();
    } else {
        if (g_font_label != nullptr) ImGui::PushFont(g_font_label);
        dl->AddText(ImVec2(p.x + 12, p.y + 10), kColMutedFg,
                    "collecting latency samples - one every 100 ms");
        if (g_font_label != nullptr) ImGui::PopFont();
    }
    ImGui::Dummy(ImVec2(width, height)); // item for hover/wheel
    const bool hovered = ImGui::IsItemHovered();
    if (hovered && ImGui::GetIO().MouseWheel != 0.0f) {
        LatencyRing& rw = const_cast<LatencyRing&>(r);
        rw.zoom = rw.zoom * (ImGui::GetIO().MouseWheel > 0 ? 1.25f : 0.8f);
        rw.zoom = rw.zoom < 0.25f ? 0.25f : (rw.zoom > 8.0f ? 8.0f : rw.zoom);
    }
}

// audit trail: fixed-size UI ring (no per-frame allocation), newest first
constexpr std::size_t kAuditUiCap = 512;
hft::UiAuditEvent g_audit_tail[kAuditUiCap];
std::size_t g_audit_tail_len = 0;

void audit_view_push(const hft::UiAuditEvent& ev) {
    if (g_audit_tail_len < kAuditUiCap) {
        g_audit_tail[g_audit_tail_len++] = ev;
    } else {
        std::memmove(g_audit_tail, g_audit_tail + 1,
                     (kAuditUiCap - 1) * sizeof(hft::UiAuditEvent));
        g_audit_tail[kAuditUiCap - 1] = ev;
    }
}

const char* audit_kind_name(std::uint32_t kind) {
    switch (kind) {
        case hft::UiAudit_Open: return "OPEN";
        case hft::UiAudit_Fill: return "FILL";
        case hft::UiAudit_Reject: return "REJECT";
        case hft::UiAudit_Close: return "CLOSE";
        case hft::UiAudit_Mirror: return "MIRROR";
        case hft::UiAudit_Pair: return "PAIR";
        case hft::UiAudit_Revert: return "REVERT";
        case hft::UiAudit_Hold: return "HOLD";
        case hft::UiAudit_Skip: return "SKIP";
        default: return "system";
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    const char* ui_bridge_ns = std::getenv("HFT_UI_BRIDGE");
    hft::UiReader ui_reader(ui_bridge_ns);
    hft::UiMetaReader meta_reader(ui_bridge_ns);
    hft::UiControls ui_controls(ui_bridge_ns); // UI -> engine command push
    hft::Connections conns = hft::load_connections(); // editors (saved via Save)
    hft::UiSnapshot snap{};
    hft::UiMetaBlob meta{};
    hft::UiMetaBlob meta_last{};
    bool meta_seen = false;

    // One controlling UI per machine. A second instance is read-only so two
    // windows cannot race the command ring (restart/arm/flatten).
    std::wstring ctl_name = L"hft_ui_control_v1";
    if (ui_bridge_ns != nullptr && ui_bridge_ns[0] != '\0') {
        ctl_name += L"_";
        for (const char* p = ui_bridge_ns; *p != '\0'; ++p)
            ctl_name.push_back(static_cast<wchar_t>(
                static_cast<unsigned char>(*p)));
    }
    HANDLE ui_mutex = CreateMutexW(nullptr, TRUE, ctl_name.c_str());
    const bool observer =
        ui_mutex != nullptr && GetLastError() == ERROR_ALREADY_EXISTS;
    const bool can_control =
        ui_mutex != nullptr && !observer && ui_controls.valid();
    if (observer) {
        // The observer must not keep the control mutex object alive, or every
        // later UI (even after the controller closes) would still see it and
        // stay read-only.
        CloseHandle(ui_mutex);
        ui_mutex = nullptr;
    }

    bool entries_pause_ui = false; // local fallback when meta is absent
    hft::Nanos flatten_arm_until = 0;
    hft::Nanos flatten_arm_at = 0;
    hft::Nanos flatten_one_until = 0;
    hft::Nanos flatten_one_at = 0;
    std::string flatten_one_target;
    int  sel_engine = 0;
    bool conns_dirty = false;
    bool conns_restart = false;
    float conns_saved_flash = 0.0f;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"hft_ui";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName,
                                L"hft-platform - Low Latency",
                                WS_OVERLAPPEDWINDOW, 80, 60, 1480, 900, nullptr,
                                nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) return 1;
    if (!CreateDeviceD3D(hwnd)) { CleanupDeviceD3D(); return 1; }
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;

    // Fonts: monospace numerics (bundled JetBrains Mono, Consolas fallback)
    // + Segoe UI labels for prose.
    g_font_mono =
        io.Fonts->AddFontFromFileTTF("assets/fonts/JetBrainsMono-Regular.ttf",
                                     17.0f);
    if (g_font_mono == nullptr)
        g_font_mono =
            io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consola.ttf", 17.0f);
    g_font_label =
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 17.0f);
    io.FontDefault = g_font_mono;

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
    apply_oled_theme();

    bool done = false;
    auto last_frame = std::chrono::steady_clock::now();
    int current_tab = 0; // 0 Dashboard, 1 Processors, 2 Connections, 3 Audit, 4 Backtester

    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        const auto now = std::chrono::steady_clock::now();
        const float dt_ms =
            std::chrono::duration<float, std::milli>(now - last_frame).count();
        if (dt_ms < 15.0f) Sleep(2); // ~60 fps cap, non-blocking wait
        if (std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - last_frame).count() < 15.0f)
            continue;
        last_frame = now;

        // read engine state (read-only, seqlock-safe, ~100 ms fresh)
        const bool live = ui_reader.valid() && ui_reader.read_latest(snap);
        hft::UiSnapshot& s = snap;

        // Optional diagnostics mapping. Absent = v2-only bridge.
        const bool meta_ok = meta_reader.valid() && meta_reader.read_latest(meta);
        if (meta_ok) {
            sanitize_meta(meta);
            meta_last = meta;
            meta_seen = true;
        }
        const hft::Nanos ui_now = hft::now_ns();
        const bool meta_fresh =
            meta_ok && meta_last.ts_ns > 0 &&
            ui_now >= static_cast<hft::Nanos>(meta_last.ts_ns) &&
            ui_now - static_cast<hft::Nanos>(meta_last.ts_ns) < 2000000000LL;
        const bool has_meta = meta_seen;
        const hft::UiMetaBlob& M = meta_last;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // Destructive-arm hygiene: Esc cancels, any arm expires, and leaving
        // Processors cancels (a hidden armed flatten must not survive a tab
        // switch).
        if (ImGui::IsKeyPressed(ImGuiKey_Escape) || current_tab != 1) {
            flatten_arm_until = 0;
            flatten_one_until = 0;
            flatten_one_target.clear();
        }
        if (flatten_arm_until != 0 && ui_now >= flatten_arm_until)
            flatten_arm_until = 0;
        if (flatten_one_until != 0 && ui_now >= flatten_one_until) {
            flatten_one_until = 0;
            flatten_one_target.clear();
        }

        // Window identity: DEMO/LIVE + account + role, so two windows can
        // never be confused in the taskbar.
        static hft::Nanos last_title_ns = 0;
        if (ui_now - last_title_ns > 1000000000LL) {
            last_title_ns = ui_now;
            const char* env_txt =
                meta_fresh ? (M.env[0] ? M.env : "?")
                           : (has_meta ? "STALE" : "META OFF");
            const char* acct_txt =
                meta_fresh && M.account[0] ? M.account : "-";
            char title[160];
            if (std::strcmp(acct_txt, "-") != 0)
                std::snprintf(title, sizeof(title), "hft_ui - %s - %s%s",
                              env_txt, acct_txt,
                              observer ? " [OBSERVER]" : "");
            else
                std::snprintf(title, sizeof(title), "hft_ui - %s%s",
                              env_txt,
                              observer ? " [OBSERVER]" : "");
            SetWindowTextA(hwnd, title);
        }

        const ImVec2 view = ImGui::GetMainViewport()->Pos;
        const ImVec2 view_sz = ImGui::GetMainViewport()->Size;
        ImGui::SetNextWindowPos(view);
        ImGui::SetNextWindowSize(view_sz);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("root", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoScrollbar);

        // ---- Title bar -------------------------------------------------
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColPrimary);
        ImGui::BeginChild("title", ImVec2(0, 36), ImGuiChildFlags_Borders);
        const bool engine_live =
            live && (ui_now - static_cast<hft::Nanos>(s.ts_ns)) < 2000000000LL;
        const std::int64_t bridge_ms =
            live ? (ui_now - static_cast<hft::Nanos>(s.ts_ns)) / 1000000LL : -1;
        const char* env_txt =
            meta_fresh ? (M.env[0] ? M.env : "?")
                       : (has_meta ? "STALE" : "META OFF");
        if (g_font_label != nullptr) ImGui::PushFont(g_font_label);
        ImGui::SetCursorPosX(12);
        ImGui::SetCursorPosY(8);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(env_color(env_txt)),
                           "%s", env_txt);
        ImGui::SameLine();
        ImGui::TextUnformatted("hft-platform");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "UI build   %s\nENGINE     %s\nmode %s | host %s | account %s",
                kUiBuild,
                meta_fresh ? (M.build[0] ? M.build : "-")
                           : (has_meta ? "metadata stale" : "meta off (v2 bridge)"),
                meta_fresh ? M.mode : "-", meta_fresh ? M.host : "-",
                meta_fresh && M.account[0] ? M.account : "-");
        }
        if (meta_fresh) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s  %s  acct %s", M.mode, M.host,
                                M.account[0] ? M.account : "-");
        } else {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", has_meta ? "metadata stale"
                                               : "bridge v2");
        }
        if (observer) {
            ImGui::SameLine();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(kColWarnFg), "OBSERVER");
        }
        ImGui::SameLine(view_sz.x - 470);
        ImGui::SetCursorPosY(8);
        status_pill(engine_live, "ENGINE LIVE", "ENGINE STALE");
        ImGui::SameLine();
        ImGui::TextDisabled("bridge %s", fmt_age_ms(bridge_ms).c_str());
        ImGui::SameLine(view_sz.x - 255);
        ImGui::SetCursorPosY(8);
        char utc_t[64];
        format_utc(live ? s.ts_ns : static_cast<std::uint64_t>(ui_now), utc_t,
                   sizeof(utc_t));
        ImGui::TextUnformatted(utc_t);
        if (g_font_label != nullptr) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor();

        // ---- Navigation bar --------------------------------------------
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSecondary);
        ImGui::BeginChild("nav", ImVec2(0, 38), ImGuiChildFlags_Borders);
        const char* tabs[] = {"Dashboard", "Processors", "Connections",
                              "Orders / Audit", "Backtester"};
        for (int i = 0; i < 5; ++i) {
            if (i) ImGui::SameLine();
            ImGui::SetCursorPosY(6);
            const bool sel = current_tab == i;
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  sel ? kColMuted : kColSecondary);
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  sel ? kColForeground : kColMutedFg);
            if (ImGui::Button(tabs[i], ImVec2(160, 26))) current_tab = i;
            ImGui::PopStyleColor(2);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();

        // Alert strip under the navigation: the one line an operator must not
        // miss, concatenated from live truth (not from cached counters).
        draw_alert_bar(M, meta_fresh, has_meta, engine_live, observer,
                       static_cast<double>(bridge_ms), ui_now);

        // ---- Content area ------------------------------------------------
        const float status_h = 28.0f;
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const float content_h = avail.y - status_h - 8.0f > 120.0f
                                    ? avail.y - status_h - 8.0f
                                    : 120.0f;
        const ImVec2 content_sz(avail.x, content_h);
        if (current_tab == 0) {
            ImGui::BeginChild("dash", content_sz);
            // Overview metric strip
            if (ImGui::BeginTable("m", 4, ImGuiTableFlags_Borders |
                                            ImGuiTableFlags_SizingStretchSame)) {
                ImGui::TableSetupColumn("ticks");
                ImGui::TableSetupColumn("orders");
                ImGui::TableSetupColumn("feed latency");
                ImGui::TableSetupColumn("state");
                ImGui::TableHeadersRow();
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu consumed",
                            (unsigned long long)s.ticks_popped);
                ImGui::TextDisabled("%llu pushed",
                                    (unsigned long long)s.ticks_pushed);
                ImGui::TableNextColumn();
                ImGui::Text("%llu orders", (unsigned long long)s.orders_sent);
                ImGui::TextDisabled("%llu fills  %llu rejects",
                                    (unsigned long long)s.fills,
                                    (unsigned long long)s.rejects);
                ImGui::TableNextColumn();
                const double avg =
                    s.latency_n
                        ? (double)s.latency_sum_ns / (double)s.latency_n / 1e6
                        : 0.0;
                ImGui::Text("avg %.1f ms", avg);
                ImGui::TextDisabled("max %.1f ms",
                                    (double)s.latency_max_ns / 1e6);
                ImGui::TableNextColumn();
                status_pill(s.ready != 0, "READY", "NOT READY");
                ImGui::Text("entries %s",
                            s.entries_enabled ? "ENABLED" : "GATED");
                ImGui::EndTable();
            }

            // Datafeed Analyse: one row per provider, age/TPS/status alongside
            // the selected (or first) engine. Missing without meta v1.
            ImGui::Spacing();
            if (meta_fresh && M.engine_count > 0) {
                int pick = 0;
                for (std::uint32_t i = 0; i < M.engine_count; ++i)
                    if (M.engines[i].open_positions > 0) {
                        pick = static_cast<int>(i);
                        break;
                    }
                section_label("DATAFEED ANALYSE");
                draw_feeds_table(M.engines[pick], ui_now, M.stale_ms,
                                 "feeds_dash");
            } else {
                ImGui::Spacing();
                ImGui::TextDisabled("Datafeed diagnostics need engine "
                                    "metadata - relaunch hft_mvp with this "
                                    "build (v2 bridge still works).");
            }

            // Per-symbol positions, fixed height: the latency chart below
            // must stay visible (a ScrollY table otherwise eats the child).
            ImGui::Spacing();
            section_label("POSITIONS");
            int active_syms = 0;
            for (std::size_t i = 0; i < hft::kUiSymSlots; ++i)
                if (s.sym[i].active) ++active_syms;
            if (active_syms < 1) active_syms = 1;
            if (active_syms > 5) active_syms = 5;
            const float pos_h = kRowHeight * static_cast<float>(active_syms) +
                                ImGui::GetTextLineHeightWithSpacing();
            if (ImGui::BeginTable("pos", 7,
                                  ImGuiTableFlags_Borders |
                                      ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_ScrollY,
                                  ImVec2(0, pos_h))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                for (const char* c :
                     {"engine", "net lots", "orders", "fills", "rejects",
                      "closes", "realized $"})
                    ImGui::TableSetupColumn(c);
                ImGui::TableHeadersRow();
                bool any_active = false;
                ImGuiListClipper clip;
                clip.Begin(static_cast<int>(hft::kUiSymSlots), kRowHeight);
                while (clip.Step()) {
                    for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                        const auto& sym = s.sym[i];
                        if (!sym.active) continue;
                        any_active = true;
                        ImGui::TableNextRow(ImGuiTableRowFlags_None,
                                            kRowHeight);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(sym.name);
                        ImGui::TableNextColumn();
                        right_text("%s", fmt_lots(sym.net_lots).c_str());
                        ImGui::TableNextColumn();
                        right_text("%llu",
                                   (unsigned long long)sym.orders);
                        ImGui::TableNextColumn();
                        right_text("%llu",
                                   (unsigned long long)sym.fills);
                        ImGui::TableNextColumn();
                        right_text("%llu",
                                   (unsigned long long)sym.rejects);
                        ImGui::TableNextColumn();
                        right_text("%llu",
                                   (unsigned long long)sym.closes);
                        ImGui::TableNextColumn();
                        ImGui::TextColored(
                            ImGui::ColorConvertU32ToFloat4(
                                pnl_color(sym.realized_cents)),
                            "%s", fmt_money_cents(sym.realized_cents).c_str());
                    }
                }
                if (!any_active) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("No active symbol slots (v2 "
                                        "bridge looked empty - see status "
                                        "above).");
                }
                ImGui::EndTable();
            }

            ImGui::Spacing();
            section_label("TICK-TO-TRADE LATENCY - 60 s WINDOW");
            if (ImGui::Button(g_latency.paused ? "Resume" : "Pause"))
                g_latency.paused = !g_latency.paused;
            ImGui::SameLine();
            if (ImGui::Button("Reset")) g_latency.reset();
            ImGui::SameLine();
            ImGui::TextDisabled("wheel = zoom");
            const double cur_avg = s.latency_n
                                       ? (double)s.latency_sum_ns /
                                             (double)s.latency_n / 1e6
                                       : 0.0;
            if (g_font_mono != nullptr) ImGui::PushFont(g_font_mono);
            ImGui::Text("avg %.1f ms   max %.1f ms   trend %s",
                        cur_avg, (double)s.latency_max_ns / 1e6,
                        cur_avg > 5.0 ? "ELEVATED" : "NORMAL");
            if (g_font_mono != nullptr) ImGui::PopFont();
            latency_chart(g_latency, content_sz.x, 150.0f, 5.0f);
            ImGui::EndChild();
        } else if (current_tab == 1) {
            ImGui::BeginChild("proc", content_sz);
            ImGui::TextUnformatted("Trading processors");
            ImGui::SameLine();
            ImGui::TextDisabled("- state from engine snapshot");

            int v2_net_syms = 0;
            for (std::size_t i = 0; i < hft::kUiSymSlots; ++i)
                if (s.sym[i].active && s.sym[i].net_lots != 0)
                    ++v2_net_syms;
            int open_all = 0;
            if (meta_fresh) {
                for (std::uint32_t i = 0; i < M.engine_count; ++i)
                    open_all += M.engines[i].open_positions;
            } else {
                open_all = s.proc_open_tickets > v2_net_syms
                               ? s.proc_open_tickets
                               : v2_net_syms;
            }

            const hft::UiEngineMeta* sel = nullptr;
            if (meta_fresh && M.engine_count > 0) {
                if (sel_engine < 0 ||
                    sel_engine >= static_cast<int>(M.engine_count))
                    sel_engine = 0;
                const float rows = static_cast<float>(
                    M.engine_count < 6u ? M.engine_count : 6u);
                const float engines_h =
                    rows * kRowHeight + ImGui::GetTextLineHeightWithSpacing();
                if (ImGui::BeginTable("engines", 9,
                                      ImGuiTableFlags_Borders |
                                          ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_ScrollY |
                                          ImGuiTableFlags_SizingFixedFit,
                                      ImVec2(0, engines_h))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("engine",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            160.0f);
                    ImGui::TableSetupColumn("strategy",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            95.0f);
                    ImGui::TableSetupColumn("state",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            85.0f);
                    ImGui::TableSetupColumn("net",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            85.0f);
                    ImGui::TableSetupColumn("realized",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            95.0f);
                    ImGui::TableSetupColumn("signals",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            75.0f);
                    ImGui::TableSetupColumn("orders",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            70.0f);
                    ImGui::TableSetupColumn("fills/closes",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            105.0f);
                    ImGui::TableSetupColumn("gap",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            75.0f);
                    ImGui::TableHeadersRow();
                    for (std::uint32_t i = 0; i < M.engine_count; ++i) {
                        const auto& e = M.engines[i];
                        ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
                        ImGui::TableNextColumn();
                        char label[64];
                        std::snprintf(label, sizeof(label), "%s##eng%d",
                                      e.name, static_cast<int>(i));
                        if (ImGui::Selectable(
                                label, sel_engine == static_cast<int>(i),
                                ImGuiSelectableFlags_SpanAllColumns |
                                    ImGuiSelectableFlags_AllowOverlap,
                                ImVec2(0, kRowHeight))) {
                            if (sel_engine != static_cast<int>(i)) {
                                sel_engine = static_cast<int>(i);
                                flatten_one_until = 0;
                                flatten_one_target.clear();
                            }
                        }
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%s", e.strategy);
                        ImGui::TableNextColumn();
                        const char* st =
                            e.stopped ? "STOPPED"
                                      : (e.entries_paused ? "PAUSED"
                                                         : ((e.exec_blocked ||
                                                             e.slip_blocked)
                                                                ? "GUARDED"
                                                                : "RUNNING"));
                        const ImU32 stc =
                            e.stopped ? kColIdle
                                      : (e.entries_paused
                                             ? kColWarnFg
                                             : ((e.exec_blocked ||
                                                 e.slip_blocked)
                                                    ? kColNegative
                                                    : kColPositive));
                        ImGui::TextColored(
                            ImGui::ColorConvertU32ToFloat4(stc), "%s", st);
                        ImGui::TableNextColumn();
                        right_text("%s", fmt_lots(e.net_lots).c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextColored(
                            ImGui::ColorConvertU32ToFloat4(
                                pnl_color(e.realized_cents)),
                            "%s", fmt_money_cents(e.realized_cents).c_str());
                        ImGui::TableNextColumn();
                        right_text("%llu",
                                   static_cast<unsigned long long>(e.signals));
                        ImGui::TableNextColumn();
                        right_text("%llu",
                                   static_cast<unsigned long long>(e.orders));
                        ImGui::TableNextColumn();
                        right_text("%llu / %llu",
                                   static_cast<unsigned long long>(e.fills),
                                   static_cast<unsigned long long>(e.closes));
                        ImGui::TableNextColumn();
                        right_text("%.1f pt",
                                   static_cast<double>(e.gap_x100) / 100.0);
                    }
                    ImGui::EndTable();
                }
                sel = &M.engines[sel_engine];
                ImGui::Spacing();
                section_label("DATAFEED ANALYSE");
                draw_feeds_table(*sel, ui_now, M.stale_ms, "feeds_proc");
                ImGui::Spacing();
                section_label("PROTECTION");
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(
                        sel->exec_blocked ? kColNegative : kColPositive),
                    "Execution Control  %s  (%d above / %d consecutive)",
                    sel->exec_blocked ? "PAUSED - RESTART REQUIRED" : "SAFE",
                    sel->exec_total, sel->exec_consec);
                ImGui::SameLine(0.0f, 24.0f);
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(
                        sel->slip_blocked ? kColNegative : kColPositive),
                    "Slippage Control  %s  (%d above / %d consecutive)",
                    sel->slip_blocked ? "PAUSED - RESTART REQUIRED" : "SAFE",
                    sel->slip_total, sel->slip_consec);
                ImGui::TextDisabled("Order spacing: %dms  |  open positions: %d",
                                    sel->spacing_remain_ms,
                                    sel->open_positions);
            } else if (has_meta) {
                ImGui::TextDisabled("Engine metadata is stale - the engine "
                                    "process stopped responding. Showing the "
                                    "last v2 snapshot below.");
            } else {
                ImGui::TextDisabled("V2-only bridge: no engine metadata for "
                                    "feed, guard or per-processor diagnostics. "
                                    "Relaunch hft_mvp with this build for the "
                                    "full view.");
            }

            if (sel == nullptr) {
                // V2 single-processor snapshot fallback.
                const char* kind_lbl =
                    s.proc_kind == 1 ? "OneLeg momentum"
                    : (s.proc_kind == 2 ? "TwoLeg hedge"
                    : (s.proc_kind == 3 ? "ML alpha" : "no processor"));
                ImGui::SeparatorText(kind_lbl);
                ImGui::Text("%s  |  %s  |  tickets %d  |  armed %s",
                            s.proc_name[0] ? s.proc_name : "-",
                            s.proc_stopped ? "STOPPED (UI)" : "running",
                            s.proc_open_tickets,
                            s.proc_armed ? "YES" : "no");
                if (s.proc_kind == 1) {
                    ImGui::Text("fast / slow px: %.2f / %.2f   gap %.2f pt "
                                "(min %.2f)",
                                s.one_leg.fast_px, s.one_leg.slow_px,
                                s.one_leg.gap_pts, s.one_leg.min_gap_pts);
                } else if (s.proc_kind == 2) {
                    ImGui::Text("leg A %.2f/%.2f   leg B %.2f/%.2f   entry "
                                "%.2f  combined %.2f/%.0f",
                                s.two_leg.a_bid, s.two_leg.a_ask,
                                s.two_leg.b_bid, s.two_leg.b_ask,
                                s.two_leg.entry_gap_pts,
                                s.two_leg.combined_pts,
                                s.two_leg.combined_target);
                } else if (s.proc_kind == 3) {
                    ImGui::Text("w %.3f %.3f %.3f %.3f   b %.3f   score "
                                "%.3f / %.2f   updates %llu",
                                s.ml.w0, s.ml.w1, s.ml.w2, s.ml.w3, s.ml.b,
                                s.ml.last_score, s.ml.threshold,
                                static_cast<unsigned long long>(
                                    s.ml.online_updates));
                }
            }

            ImGui::Spacing();
            ImGui::Separator();
            const char* tgt = sel != nullptr ? sel->name :
                              (s.proc_name[0] ? s.proc_name : "");
            const bool present = tgt[0] != '\0';
            const bool stopped = sel != nullptr ? sel->stopped != 0
                                                : s.proc_stopped != 0;

            // A hedge is one position, not two orders: the engine expands a
            // targeted flatten to the sibling leg of the same symbol. Show the
            // full ticket count and say PAIR, never "leg A only".
            const bool hedge_sel = sel != nullptr && sel->kind == 2;
            int open_tgt = 0;
            if (sel != nullptr) {
                open_tgt = sel->open_positions;
                if (hedge_sel) {
                    open_tgt = 0;
                    for (std::uint32_t i = 0; i < M.engine_count; ++i) {
                        const auto& e = M.engines[i];
                        if (e.kind == 2 &&
                            std::strncmp(e.symbol, sel->symbol,
                                        sizeof(e.symbol)) == 0)
                            open_tgt += e.open_positions;
                    }
                }
            } else if (!meta_fresh) {
                open_tgt = s.proc_open_tickets > 0 ? s.proc_open_tickets
                                                  : v2_net_syms;
            }

            // Pause is engine truth when metadata is present; the local flag
            // is only the v2-only bridge fallback xor an optimistic toggle.
            const bool paused_now =
                meta_fresh ? (M.entries_paused != 0) : entries_pause_ui;

            ImGui::BeginDisabled(!can_control);
            if (ImGui::Button(paused_now ? "Resume entries" : "Pause entries",
                              ImVec2(150, 28))) {
                entries_pause_ui = !paused_now;
                ui_controls.push_command(paused_now ? hft::UiCmdResumeEntries
                                                    : hft::UiCmdPauseEntries);
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(!present);
            if (ImGui::Button(stopped ? "START processor" : "STOP processor",
                              ImVec2(160, 28))) {
                ui_controls.push_command(stopped ? hft::UiCmdStrategyStart
                                                 : hft::UiCmdStrategyStop,
                                         tgt);
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(open_tgt <= 0 || sel == nullptr);
            if (sel != nullptr && flatten_one_until != 0 &&
                flatten_one_target == tgt) {
                char fl[96];
                const int secs_left = static_cast<int>(
                    (flatten_one_until - ui_now + 999999999LL) / 1000000000LL);
                if (hedge_sel)
                    std::snprintf(fl, sizeof(fl),
                                  "CONFIRM FLATTEN PAIR %s (%d)",
                                  sel->symbol, open_tgt);
                else
                    std::snprintf(fl, sizeof(fl), "CONFIRM FLATTEN %s (%d)",
                                  tgt, open_tgt);
                ImGui::PushStyleColor(ImGuiCol_Button, kColDangerSolid);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColDangerHover);
                ImGui::PushStyleColor(ImGuiCol_Text, kColForeground);
                if (ImGui::Button(fl, ImVec2(200, 28))) {
                    if (ui_now >= flatten_one_at + 500000000LL) {
                        ui_controls.push_command(hft::UiCmdFlattenAll, tgt);
                        flatten_one_until = 0;
                        flatten_one_target.clear();
                        flatten_arm_until = 0;
                    }
                }
                ImGui::PopStyleColor(3);
                ImGui::SameLine();
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                    "Esc cancels - %ds", secs_left);
            } else {
                char fl[96];
                if (hedge_sel)
                    std::snprintf(fl, sizeof(fl), "FLATTEN PAIR %s (%d)",
                                  sel->symbol, open_tgt);
                else if (sel != nullptr)
                    std::snprintf(fl, sizeof(fl), "FLATTEN %s (%d)", tgt,
                                  open_tgt);
                else
                    std::snprintf(fl, sizeof(fl), "FLATTEN ENGINE");
                if (ImGui::Button(fl, ImVec2(200, 28))) {
                    flatten_one_until = ui_now + 5000000000LL;
                    flatten_one_at = ui_now;
                    flatten_one_target = tgt;
                    flatten_arm_until = 0;
                }
            }
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 24.0f);
            ImGui::BeginDisabled(open_all <= 0);
            if (flatten_arm_until != 0) {
                char fl[96];
                const int secs_left = static_cast<int>(
                    (flatten_arm_until - ui_now + 999999999LL) / 1000000000LL);
                std::snprintf(fl, sizeof(fl), "CONFIRM FLATTEN ALL (%d)",
                              open_all);
                ImGui::PushStyleColor(ImGuiCol_Button, kColDangerSolid);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColDangerHover);
                ImGui::PushStyleColor(ImGuiCol_Text, kColForeground);
                if (ImGui::Button(fl, ImVec2(200, 28))) {
                    if (ui_now >= flatten_arm_at + 500000000LL) {
                        ui_controls.push_command(hft::UiCmdFlattenAll);
                        flatten_arm_until = 0;
                        flatten_one_until = 0;
                        flatten_one_target.clear();
                    }
                }
                ImGui::PopStyleColor(3);
                ImGui::SameLine();
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                    "Esc cancels - %ds", secs_left);
            } else {
                char fl[64];
                std::snprintf(fl, sizeof(fl), "FLATTEN ALL (%d)", open_all);
                ImGui::PushStyleColor(ImGuiCol_Button, kColDangerSolid);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColDangerHover);
                ImGui::PushStyleColor(ImGuiCol_Text, kColForeground);
                if (ImGui::Button(fl, ImVec2(200, 28))) {
                    flatten_arm_until = ui_now + 5000000000LL;
                    flatten_arm_at = ui_now;
                    flatten_one_until = 0;
                    flatten_one_target.clear();
                }
                ImGui::PopStyleColor(3);
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            if (hedge_sel)
                ImGui::TextDisabled(
                    "Hedge pair: a targeted flatten closes both legs of %s.",
                    sel->symbol);
            if (observer)
                ImGui::TextDisabled(
                    "Observer mode: close the controlling hft_ui, then restart "
                    "this instance to take control.");
            ImGui::EndChild();
        } else if (current_tab == 2) {
            ImGui::BeginChild("conn", content_sz);
            ImGui::TextUnformatted("Connections");
            ImGui::SameLine();
            if (observer)
                ImGui::TextDisabled("- OBSERVER (editing disabled)");
            else if (conns_dirty)
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                    "- UNSAVED CHANGES");
            else
                ImGui::TextDisabled("- saved profiles");
            ImGui::TextDisabled(
                "Passwords are encrypted with Windows DPAPI (this PC/user). "
                "The engine reads its profile at startup only.");
            if (conns_saved_flash > 0.0f) {
                conns_saved_flash -= ImGui::GetIO().DeltaTime;
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColAccent),
                    "Saved. Changes take effect after the engine is restarted.");
            }
            if (conns_restart)
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                    "RESTART REQUIRED: the running engine still uses the "
                    "previous profile. Stop hft_mvp, start it again, then "
                    "reopen this UI.");
            ImGui::Spacing();
            ImGui::BeginDisabled(observer);

            const auto text_field = [&](const char* label, const char* id,
                                        std::string& value,
                                        ImGuiInputTextFlags flags = 0) {
                ImGui::TextDisabled("%s", label);
                ImGui::SetNextItemWidth(420.0f);
                if (ImGui::InputText(id, &value, flags)) conns_dirty = true;
                ImGui::Spacing();
            };
            const auto int_field = [&](const char* label, const char* id,
                                       int& value) {
                ImGui::TextDisabled("%s", label);
                ImGui::SetNextItemWidth(120.0f);
                if (ImGui::InputInt(id, &value)) conns_dirty = true;
            };
            const auto password_field = [&](const char* label, const char* id,
                                            std::string& value,
                                            const char* clear_id) {
                ImGui::TextDisabled("%s", label);
                ImGui::SetNextItemWidth(420.0f);
                if (ImGui::InputText(id, &value,
                                     ImGuiInputTextFlags_Password))
                    conns_dirty = true;
                if (value.empty())
                    text_colored(kColWarnFg,
                                 "empty - not stored on this PC");
                else
                    text_colored(kColPositive,
                                 "stored (DPAPI, masked)");
                ImGui::SameLine();
                if (ImGui::SmallButton(clear_id)) {
                    value.clear();
                    conns_dirty = true;
                }
                ImGui::Spacing();
            };

            ImGui::SeparatorText("MT5 bridge - slow execution");
            ImGui::TextDisabled(
                "The EA bridge needs the ports only. Login/password/server "
                "below are the terminal login, kept as reference.");
            text_field("Profile name", "##mt5_name", conns.mt5.name);
            int feed_port = conns.mt5.feeder_port;
            int exec_port = conns.mt5.executor_port;
            int_field("Feeder port (MqlPriceFeeder)", "##mt5_feed", feed_port);
            conns.mt5.feeder_port = static_cast<std::uint16_t>(
                feed_port < 0 ? 0 : (feed_port > 65535 ? 65535 : feed_port));
            int_field("Executor port (MqlTradeExecutor)", "##mt5_exec",
                      exec_port);
            conns.mt5.executor_port = static_cast<std::uint16_t>(
                exec_port < 0 ? 0 : (exec_port > 65535 ? 65535 : exec_port));
            if (ImGui::CollapsingHeader("Terminal reference (not used by bridge)")) {
                text_field("Login (MT5 account)", "##mt5_login",
                           conns.mt5.login);
                password_field("Password (terminal login)", "##mt5_pw",
                               conns.mt5.password, "Clear##mt5_pw");
                text_field("Server", "##mt5_server", conns.mt5.server);
            }

            ImGui::SeparatorText("cTrader / cFIX - quote and execution");
            text_field("Profile name", "##cfix_name", conns.cfix.name);
            text_field("Host", "##cfix_host", conns.cfix.host);
            int_field("Quote port (plain)", "##cfix_pp", conns.cfix.port_plain);
            password_field("FIX API password", "##cfix_pw",
                           conns.cfix.password, "Clear##cfix_pw");
            text_field("SenderCompID", "##cfix_sender",
                       conns.cfix.sender_comp_id);
            text_field("TargetCompID", "##cfix_target",
                       conns.cfix.target_comp_id);
            ImGui::TextDisabled("Username: engine config (cfix_username)");
            ImGui::TextDisabled("SenderSubID: engine assigns QUOTE for the "
                                "quote session, TRADE for orders");
            ImGui::TextDisabled("SSL port %d stored, not active: FIX sessions "
                                "are plain TCP until TLS wiring lands.",
                                conns.cfix.port_ssl);

            ImGui::SeparatorText("hftfeed (FIX 4.4 trial - postponed)");
            text_field("Login (email, 553=)", "##hf_login",
                       conns.hftfeed.login);
            password_field("Password", "##hf_pw", conns.hftfeed.password,
                           "Clear##hf_pw");
            text_field("Host", "##hf_host", conns.hftfeed.host);
            int_field("Port", "##hf_port", conns.hftfeed.port);
            text_field("SenderCompID", "##hf_sender",
                       conns.hftfeed.sender_comp_id);
            text_field("TargetCompID", "##hf_target",
                       conns.hftfeed.target_comp_id);
            ImGui::TextDisabled("SenderSubID/TargetSubID: engine assigns QUOTE");

            ImGui::Spacing();
            const bool dirty_now = conns_dirty;
            ImGui::BeginDisabled(!dirty_now || observer);
            ImGui::PushStyleColor(ImGuiCol_Button, kColAccent);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColAccent);
            ImGui::PushStyleColor(ImGuiCol_Text, kColBackground);
            if (ImGui::Button("Save connections", ImVec2(200, 30))) {
                hft::save_connections(conns);
                conns_dirty = false;
                conns_restart = true;
                conns_saved_flash = 3.0f;
            }
            ImGui::PopStyleColor(3);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Reload from disk", ImVec2(160, 30))) {
                conns = hft::load_connections();
                conns_dirty = false;
                conns_restart = false;
            }
            ImGui::EndDisabled();
            ImGui::EndChild();
        } else if (current_tab == 4) {
            ImGui::BeginChild("bt", content_sz);
            ImGui::TextUnformatted("Backtester");
            ImGui::SameLine();
            ImGui::TextDisabled("- standalone replay engine, not this window");
            ImGui::Spacing();

            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                "The counters below are the LIVE engine snapshot, not a "
                "backtest result.");
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                                   ImGui::GetContentRegionAvail().x);
            ImGui::TextDisabled(
                "UI-P0 removed the in-window RUN button: it spawned a second "
                "hft_mvp on the same UI bridge without capturing its output, "
                "so a run could silently overwrite the live snapshot.");
            ImGui::PopTextWrapPos();
            ImGui::Spacing();

            if (ImGui::BeginTable("bt_live", 2,
                           ImGuiTableFlags_Borders |
                               ImGuiTableFlags_SizingStretchProp |
                               ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("live session");
                ImGui::TableSetupColumn("value");
                ImGui::TableHeadersRow();
                const auto row = [&](const char* k, const char* v) {
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", k);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(v);
                };
                char b[64];
                std::snprintf(b, sizeof(b), "%llu",
                              static_cast<unsigned long long>(s.ticks_popped));
                row("ticks consumed", b);
                std::snprintf(b, sizeof(b), "%llu",
                              static_cast<unsigned long long>(s.ticks_pushed));
                row("ticks pushed", b);
                std::snprintf(b, sizeof(b), "%llu",
                              static_cast<unsigned long long>(s.orders_sent));
                row("orders", b);
                std::snprintf(b, sizeof(b), "%llu",
                              static_cast<unsigned long long>(s.fills));
                row("fills", b);
                std::snprintf(b, sizeof(b), "%llu",
                              static_cast<unsigned long long>(s.rejects));
                row("rejects", b);
                ImGui::EndTable();
            }

            ImGui::Spacing();
            ImGui::BeginDisabled(true);
            ImGui::Button("RUN BACKTEST IN THIS WINDOW", ImVec2(300, 30));
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled(
                "UI-P1: isolated bridge + recorded .ticks + measured latency/"
                "slippage model, per WP7 BackTester.");
            ImGui::Spacing();
            ImGui::TextDisabled(
                "Until then use the CLI: hft_backtest <config.json> <file.tfx> "
                "[file2.tfx ...]");
            ImGui::TextDisabled("UI build %s | bridge v2 + engine meta v1",
                                kUiBuild);
            ImGui::EndChild();
        } else if (current_tab == 3) {
            ImGui::BeginChild("audit", content_sz);
            ImGui::TextUnformatted("Orders / Audit");
            ImGui::SameLine();
            ImGui::TextDisabled("- newest first - %zu events",
                                g_audit_tail_len);

            static bool audit_hold = false;
            static int  audit_eng = -1;
            static int  audit_kind = -1;
            static char audit_text[64] = {};
            static char audit_export_msg[96] = {};

            char names[24][16] = {};
            int  name_n = 0;
            for (std::size_t k = 0; k < g_audit_tail_len; ++k) {
                const char* en = g_audit_tail[k].engine;
                if (en[0] == '\0') continue;
                bool seen = false;
                for (int j = 0; j < name_n; ++j)
                    if (std::strcmp(names[j], en) == 0) { seen = true; break; }
                if (!seen && name_n < 24) {
                    std::snprintf(names[name_n], sizeof(names[name_n]), "%s",
                                  en);
                    ++name_n;
                }
            }
            if (audit_eng >= name_n) audit_eng = -1;

            auto each_filtered = [&](auto&& fn) {
                int matched = 0;
                for (int i = static_cast<int>(g_audit_tail_len) - 1;
                     i >= 0; --i) {
                    const auto& e = g_audit_tail[i];
                    if (audit_eng >= 0 &&
                        std::strcmp(e.engine, names[audit_eng]) != 0)
                        continue;
                    if (audit_kind >= 0 &&
                        static_cast<int>(e.kind) != audit_kind)
                        continue;
                    if (!contains_ci(e.text, audit_text)) continue;
                    fn(e);
                    ++matched;
                }
                return matched;
            };
            if (ImGui::Button(audit_hold ? "Resume updates" : "Hold updates",
                              ImVec2(130, 26)))
                audit_hold = !audit_hold;
            ImGui::SameLine();
            if (ImGui::Button("Copy latest 200", ImVec2(150, 26))) {
                std::string out;
                int copied = 0;
                for (int i = static_cast<int>(g_audit_tail_len) - 1;
                     i >= 0 && copied < 200; --i) {
                    const auto& e = g_audit_tail[i];
                    if (audit_eng >= 0 &&
                        std::strcmp(e.engine, names[audit_eng]) != 0)
                        continue;
                    if (audit_kind >= 0 &&
                        static_cast<int>(e.kind) != audit_kind)
                        continue;
                    if (!contains_ci(e.text, audit_text)) continue;
                    char ts[64];
                    format_utc(e.ts_ns, ts, sizeof(ts));
                    out += ts;
                    out += " | ";
                    out += e.engine;
                    out += " | ";
                    out += audit_kind_name(e.kind);
                    out += " | ";
                    out += e.text;
                    out += "\n";
                    ++copied;
                }
                ImGui::SetClipboardText(out.c_str());
            }
            ImGui::SameLine();
            if (ImGui::Button("Export CSV", ImVec2(110, 26))) {
                char path[96];
                std::snprintf(path, sizeof(path), "audit_export_%lld.csv",
                              static_cast<long long>(ui_now / 1000000000LL));
                std::ofstream f(path);
                if (!f) {
                    std::snprintf(audit_export_msg,
                                  sizeof(audit_export_msg),
                                  "export FAILED: cannot write %s", path);
                } else {
                    const auto csv_field = [](const std::string& s) {
                        if (s.find_first_of(",\"\n\r") == std::string::npos)
                            return s;
                        std::string q = "\"";
                        for (char c : s) {
                            if (c == '"') q += '"';
                            q += c;
                        }
                        q += '"';
                        return q;
                    };
                    f << "ts_utc,engine,kind,text\n";
                    const int rows =
                        each_filtered([&](const hft::UiAuditEvent& e) {
                            char ts[64];
                            format_utc(e.ts_ns, ts, sizeof(ts));
                            f << ts << ',' << csv_field(e.engine) << ','
                              << audit_kind_name(e.kind) << ','
                              << csv_field(e.text) << '\n';
                        });
                    std::snprintf(audit_export_msg,
                                  sizeof(audit_export_msg),
                                  "exported %d rows -> %s", rows, path);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Clear view", ImVec2(100, 26)))
                g_audit_tail_len = 0;
            if (audit_export_msg[0])
                text_colored(std::strstr(audit_export_msg, "FAILED") != nullptr
                                ? kColNegative
                                : kColPositive,
                            "%s", audit_export_msg);
            ImGui::TextDisabled("filters");
            ImGui::SameLine();
            ImGui::TextDisabled("engine");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(150.0f);
            const char* eng_cur =
                audit_eng >= 0 ? names[audit_eng] : "all";
            if (ImGui::BeginCombo("##eng_filter", eng_cur)) {
                if (ImGui::Selectable("all", audit_eng < 0)) audit_eng = -1;
                for (int j = 0; j < name_n; ++j)
                    if (ImGui::Selectable(names[j], audit_eng == j))
                        audit_eng = j;
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("kind");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140.0f);
            const char* kind_cur =
                audit_kind >= 0 ? audit_kind_name(audit_kind) : "all";
            if (ImGui::BeginCombo("##kind_filter", kind_cur)) {
                if (ImGui::Selectable("all", audit_kind < 0)) audit_kind = -1;
                for (int k = 0; k <= 9; ++k)
                    if (ImGui::Selectable(audit_kind_name(k), audit_kind == k))
                        audit_kind = k;
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(200.0f);
            ImGui::InputTextWithHint("##text_filter", "contains text...",
                                     audit_text, sizeof(audit_text));

            std::uint64_t missed = 0;
            if (!audit_hold) {
                hft::UiAuditEvent ev[128];
                const std::size_t n =
                    ui_reader.valid() ? ui_reader.drain_audit(ev, 128, &missed)
                                     : 0;
                for (std::size_t i = 0; i < n; ++i)
                    audit_view_push(ev[i]);
            }
            if (missed)
                text_colored(kColWarnFg,
                             "UI too slow - %llu audit events dropped",
                             static_cast<unsigned long long>(missed));
            else if (audit_hold)
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                    "HOLD - list frozen; the engine keeps auditing");

            ImGui::Spacing();
            const float table_h = ImGui::GetContentRegionAvail().y - 8.0f;
            if (ImGui::BeginTable("aud", 4,
                                  ImGuiTableFlags_Borders |
                                      ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_ScrollY |
                                      ImGuiTableFlags_SizingFixedFit,
                                  ImVec2(0, table_h > 120.0f ? table_h : 120.0f))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("ts", ImGuiTableColumnFlags_WidthFixed,
                                        215.0f);
                ImGui::TableSetupColumn("engine",
                                        ImGuiTableColumnFlags_WidthFixed, 110.0f);
                ImGui::TableSetupColumn("kind",
                                        ImGuiTableColumnFlags_WidthFixed, 80.0f);
                ImGui::TableSetupColumn("text",
                                        ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();

                int visible_rows = 0;
                for (int i = static_cast<int>(g_audit_tail_len) - 1; i >= 0;
                     --i) {
                    const auto& e = g_audit_tail[i];
                    if (audit_eng >= 0 &&
                        std::strcmp(e.engine, names[audit_eng]) != 0)
                        continue;
                    if (audit_kind >= 0 &&
                        static_cast<int>(e.kind) != audit_kind)
                        continue;
                    if (!contains_ci(e.text, audit_text)) continue;
                    ++visible_rows;
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
                    ImGui::TableNextColumn();
                    char ts[64];
                    format_utc(e.ts_ns, ts, sizeof(ts));
                    ImGui::TextDisabled("%s", ts);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(e.engine);
                    ImGui::TableNextColumn();
                    ImU32 kc = kColMutedFg;
                    if (e.kind == hft::UiAudit_Reject ||
                        e.kind == hft::UiAudit_Revert)
                        kc = kColNegative;
                    else if (e.kind == hft::UiAudit_Fill)
                        kc = kColPositive;
                    else if (e.kind == hft::UiAudit_Hold ||
                             e.kind == hft::UiAudit_Skip)
                        kc = kColWarnFg;
                    else if (e.kind == hft::UiAudit_Open ||
                             e.kind == hft::UiAudit_Pair)
                        kc = kColInfo;
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(kc), "%s",
                        audit_kind_name(e.kind));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(e.text);
                }
                if (visible_rows == 0) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("No audit events match the filter.");
                }
                ImGui::EndTable();
            }
            ImGui::EndChild();
        }
        // ---- Status bar ----------------------------------------------------
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSecondary);
        ImGui::SetCursorScreenPos(ImVec2(view.x, view.y + view_sz.y - 28));
        ImGui::BeginChild("status", ImVec2(view_sz.x, 28), ImGuiChildFlags_Borders);
        sample_sys_stats(g_sys);
        char utc[64];
        format_utc(live ? s.ts_ns
                        : static_cast<std::uint64_t>(ui_now),
                   utc, sizeof(utc));
        char status[640];
        if (meta_fresh && M.engine_count > 0) {
            std::uint32_t pick = 0;
            for (std::uint32_t i = 0; i < M.engine_count; ++i)
                if (M.engines[i].open_positions > 0) {
                    pick = i;
                    break;
                }
            const auto& se = M.engines[pick];
            const std::string fast_age =
                fmt_age_ns(ui_now, se.fast.last_tick_ns);
            const std::string slow_age =
                fmt_age_ns(ui_now, se.slow.last_tick_ns);
            std::snprintf(
                status, sizeof(status),
                "CPU %.0f%%  MEM %.0f%%  DISK %.0f%%  |  %s %s  |  engine %s  "
                "|  up %s  |  PID %u  |  bridge %s  |  FAST %s / SLOW %s  |  "
                "signals %llu  |  orders %llu  |  %s",
                g_sys.cpu_pct, g_sys.mem_pct, g_sys.disk_pct,
                M.env, M.mode, se.name,
                fmt_uptime_ns(s.uptime_ns).c_str(), M.pid,
                fmt_age_ms(bridge_ms).c_str(), fast_age.c_str(),
                slow_age.c_str(),
                static_cast<unsigned long long>(se.signals),
                static_cast<unsigned long long>(s.orders_sent), utc);
        } else {
            std::snprintf(status, sizeof(status),
                          "CPU %.0f%%  MEM %.0f%%  DISK %.0f%%  |  v2 "
                          "bridge  |  ticks %llu  |  orders %llu  |  %s",
                          g_sys.cpu_pct, g_sys.mem_pct, g_sys.disk_pct,
                          static_cast<unsigned long long>(s.ticks_popped),
                          static_cast<unsigned long long>(s.orders_sent), utc);
        }
        ImGui::SetCursorPosX(12);
        ImGui::SetCursorPosY(5);
        ImGui::TextUnformatted(status);
        ImGui::EndChild();
        ImGui::PopStyleColor();

        ImGui::End(); // root
        ImGui::PopStyleVar(2); // WindowRounding + WindowBorderSize (pushed pre-Begin)
        ImGui::Render();

        const float clear[4] = {0.008f, 0.024f, 0.090f, 1.0f};
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_pSwapChain->Present(1, 0); // vsync ≈ 60 fps
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}
