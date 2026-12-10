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
#include <wincodec.h> // WIC: decode the PNG logo (no stb_image dependency)
#include <wrl/client.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_stdlib.h>

#include "hft/ui_bridge.hpp"
#include "ui_common.hpp"
#include "hft/ui_bridge_v3.hpp"
#include "hft/ui_meta.hpp"
#include "hft/ui_schedule.hpp"
#include "hft/ui_trades.hpp"
#include "hft/ui_symbols.hpp"

#include "hft/types.hpp" // Lots/Px + now_ns + lots/px formatting (hft_core)
#include "connections_ui.hpp"
#include "schedule_ui.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

// ----------------------------------------------------------------------------
// DX11 boilerplate (imgui example_win32_directx11)
// ----------------------------------------------------------------------------
static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static IDXGISwapChain* g_pSwapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
static ID3D11ShaderResourceView* g_logo_srv = nullptr; // title-bar logo
static int g_logo_w = 0, g_logo_h = 0;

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

// Decode a PNG via WIC and upload it as a D3D11 SRV for the title-bar logo.
// Returns false (and leaves g_logo_srv null) if anything fails, so the UI
// degrades to no-logo rather than crashing.
static bool LoadLogoTexture(const wchar_t* path) {
    if (g_pd3dDevice == nullptr) return false;
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory))))
        return false;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(
            path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
            &decoder)))
        return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom)))
        return false;
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    const UINT stride = w * 4;
    std::vector<unsigned char> px(static_cast<size_t>(stride) * h);
    if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(px.size()),
                                px.data())))
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sub{};
    sub.pSysMem = px.data();
    sub.SysMemPitch = stride;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(g_pd3dDevice->CreateTexture2D(&desc, &sub, &tex))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = desc.Format;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    if (FAILED(g_pd3dDevice->CreateShaderResourceView(tex.Get(), &srv,
                                                      &g_logo_srv)))
        return false;
    g_logo_w = static_cast<int>(w);
    g_logo_h = static_cast<int>(h);
    return true;
}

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
// Neon-cyberpunk palette (from reference: deep indigo-black base, magenta/cyan
// neon accents, hot pink highlights). Contrast kept >= 4.5:1 on the dark base.
// Fase 0.5: single source of truth is apps/ui/ui_common.hpp; kCol* here are
// thin aliases so the rest of this 8k-line file is untouched.
using hft::ui::theme::kAccent;
using hft::ui::theme::kBackground;
using hft::ui::theme::kBorder;
using hft::ui::theme::kCard;
using hft::ui::theme::kCyanGlow;
using hft::ui::theme::kForeground;
using hft::ui::theme::kInfo;
using hft::ui::theme::kMagenta;
using hft::ui::theme::kMuted;
using hft::ui::theme::kMutedFg;
using hft::ui::theme::kNegative;
using hft::ui::theme::kPositive;
using hft::ui::theme::kPrimary;
using hft::ui::theme::kSecondary;
using hft::ui::theme::kWarn;
constexpr ImU32 kColBackground = kBackground;
constexpr ImU32 kColPrimary = kPrimary;
constexpr ImU32 kColSecondary = kSecondary;
constexpr ImU32 kColCard = kCard;
constexpr ImU32 kColMuted = kMuted;
constexpr ImU32 kColMutedFg = kMutedFg;
constexpr ImU32 kColForeground = kForeground;
constexpr ImU32 kColAccent = kAccent;
constexpr ImU32 kColDestructive = IM_COL32(0xFF, 0x2E, 0x88, 255); // hot pink
constexpr ImU32 kColBorder = kBorder;
constexpr ImU32 kColWarn = kWarn;
constexpr ImU32 kColPositive = kPositive;
constexpr ImU32 kColNegative = kNegative;
constexpr ImU32 kColInfo = kInfo;
constexpr ImU32 kColWarnFg = kWarn;
constexpr ImU32 kColIdle = IM_COL32(0x8A, 0x93, 0xB8, 255);
constexpr ImU32 kColDangerSolid = IM_COL32(0xE6, 0x1E, 0x74, 255);
constexpr ImU32 kColDangerHover = IM_COL32(0xC2, 0x16, 0x60, 255);
constexpr ImU32 kColMagenta = kMagenta;
constexpr ImU32 kColCyanGlow = kCyanGlow;
constexpr const char* kUiBuild = __DATE__ " " __TIME__;
constexpr const char* kUiCopyright = "\xC2\xA9 2027 P41j0"; // © 2027 P41j0

constexpr float kRowHeight = 26.0f;
constexpr std::size_t kLatencyRing = 600; // 100 ms snapshots = 60 s window

ImFont* g_font_mono = nullptr;  // numerics, timestamps
ImFont* g_font_label = nullptr; // labels, buttons, prose
ImFont* g_font_caption = nullptr; // small muted captions (section labels)
ImFont* g_font_kpi = nullptr;     // large mono KPI numerals
float   g_font_scale = 1.0f;
float   g_font_scale_pending = 1.0f;
bool    g_ui_high_contrast = false;
bool    g_ui_compact = false;
bool    g_sound_alerts = false;
hft::Nanos g_last_beep_ns = 0;
std::string g_layout_ini_path;

// UI-only frame timing (Debug view). Measured in this process; it is never
// published to the bridge and never feeds trading decisions.
struct UiFrameStats {
    float    last_ms = 0.0f;   // CPU work: frame start -> just before Present
    float    avg_ms = 0.0f;
    float    max_ms = 0.0f;
    float    interval_ms = 0.0f; // rendered frame interval (vsync-bound)
    std::uint32_t samples = 0;
    std::uint32_t frames = 0;
};
UiFrameStats g_frame_stats;

void build_ui_fonts(float scale) {
    if (!(scale >= 1.0f && scale <= 1.5f)) scale = 1.0f;
    g_font_scale = scale;
    g_font_scale_pending = scale;
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    const float mono_px = 17.0f * scale;
    const float label_px = 17.0f * scale;
    g_font_mono = io.Fonts->AddFontFromFileTTF(
        "assets/fonts/JetBrainsMono-Regular.ttf", mono_px);
    if (g_font_mono == nullptr)
        g_font_mono =
            io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consola.ttf",
                                         mono_px);
    g_font_label = io.Fonts->AddFontFromFileTTF(
        "C:\\Windows\\Fonts\\segoeui.ttf", label_px);
    if (g_font_label == nullptr) g_font_label = io.Fonts->AddFontDefault();
    if (g_font_mono == nullptr) g_font_mono = g_font_label;
    // Semantic type scale (Fase 7): a smaller caption and a larger KPI numeral,
    // built from the SAME atlas pass and assets (no new font files). Fall back
    // to the base faces if a size can't load.
    const float caption_px = 13.0f * scale;
    const float kpi_px = 24.0f * scale;
    g_font_caption = io.Fonts->AddFontFromFileTTF(
        "assets/fonts/JetBrainsMono-Regular.ttf", caption_px);
    if (g_font_caption == nullptr)
        g_font_caption = io.Fonts->AddFontFromFileTTF(
            "C:\\Windows\\Fonts\\segoeui.ttf", caption_px);
    if (g_font_caption == nullptr) g_font_caption = g_font_label;
    g_font_kpi = io.Fonts->AddFontFromFileTTF(
        "assets/fonts/JetBrainsMono-Regular.ttf", kpi_px);
    if (g_font_kpi == nullptr)
        g_font_kpi = io.Fonts->AddFontFromFileTTF(
            "C:\\Windows\\Fonts\\consola.ttf", kpi_px);
    if (g_font_kpi == nullptr) g_font_kpi = g_font_mono;
    io.FontDefault = g_font_mono;
}

void rebuild_ui_fonts(float scale) {
    ImGui_ImplDX11_InvalidateDeviceObjects();
    build_ui_fonts(scale);
    ImGui_ImplDX11_CreateDeviceObjects();
}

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
    c[ImGuiCol_TabSelected] = ImGui::ColorConvertU32ToFloat4(kColSecondary);
    c[ImGuiCol_TabHovered] = ImGui::ColorConvertU32ToFloat4(kColMuted);
    // Cyberpunk neon selection: magenta underline, cyan hover glow.
    c[ImGuiCol_TabSelectedOverline] =
        ImGui::ColorConvertU32ToFloat4(kColMagenta);
    c[ImGuiCol_TabDimmedSelectedOverline] =
        ImGui::ColorConvertU32ToFloat4(kColMagenta);
    c[ImGuiCol_TextLink] = ImGui::ColorConvertU32ToFloat4(kColCyanGlow);
    c[ImGuiCol_SliderGrab] = ImGui::ColorConvertU32ToFloat4(kColMagenta);
    c[ImGuiCol_SliderGrabActive] = ImGui::ColorConvertU32ToFloat4(kColCyanGlow);
    c[ImGuiCol_ResizeGrip] = ImGui::ColorConvertU32ToFloat4(kColMagenta);
    // keyboard focus ring: 2px white outline (prompt: ring/focus #FFFFFF)
    c[ImGuiCol_NavCursor] = ImGui::ColorConvertU32ToFloat4(kColForeground);
    c[ImGuiCol_NavWindowingHighlight] = ImVec4(1.0f, 1.0f, 1.0f, 0.70f);
    st.TouchExtraPadding = ImVec2(0, 0);
    if (g_ui_compact) {
        st.ItemSpacing = ImVec2(6, 4);
        st.FramePadding = ImVec2(6, 3);
        st.WindowPadding = ImVec2(8, 6);
        st.CellPadding = ImVec2(3, 2);
        st.ScrollbarSize = 12.0f;
    }
    if (g_ui_high_contrast) {
        c[ImGuiCol_TextDisabled] = ImVec4(0.82f, 0.86f, 0.91f, 1.0f);
        c[ImGuiCol_Border] = ImVec4(0.90f, 0.92f, 0.96f, 1.0f);
        c[ImGuiCol_Text] = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        c[ImGuiCol_NavCursor] = ImVec4(1.0f, 0.85f, 0.20f, 1.0f);
        c[ImGuiCol_NavWindowingHighlight] = ImVec4(1.0f, 0.85f, 0.20f, 1.0f);
        st.WindowBorderSize = 2.0f;
        st.ChildBorderSize = 2.0f;
        st.TabBarBorderSize = 2.0f;
    }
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

// Display clock: the MT4/5 server clock is EET/EEST (UTC+2 winter, UTC+3 during
// EU summer time). This affects only how timestamps are rendered, never the
// engine's internal UTC. 0 = plain UTC, 120 = UTC+2, 180 = UTC+3.
int g_display_offset_min = 120;

// Minutes to add to UTC for the EU/EET server clock at `ns` (DST automatic:
// last Sunday of March 01:00 UTC .. last Sunday of October 01:00 UTC).
int eet_offset_min(std::uint64_t ns) {
    if (ns == 0) return 120;
    const std::time_t secs = static_cast<std::time_t>(ns / 1000000000ULL);
    const std::tm utc = hft::schedule_gmtime(secs);
    const int year = utc.tm_year + 1900;
    // DST starts last Sunday of March at 01:00 UTC, ends last Sunday of
    // October at 01:00 UTC (EU rule; matches the MT5 server convention).
    std::tm a{};
    a.tm_year = year - 1900;
    a.tm_mon = 2;
    a.tm_mday = hft::schedule_last_weekday(year, 3, 0);
    a.tm_hour = 1;
    const std::time_t start = hft::schedule_timegm(&a);
    std::tm b{};
    b.tm_year = year - 1900;
    b.tm_mon = 9;
    b.tm_mday = hft::schedule_last_weekday(year, 10, 0);
    b.tm_hour = 1;
    const std::time_t end = hft::schedule_timegm(&b);
    return (secs >= start && secs < end) ? 180 : 120;
}

void format_utc(std::uint64_t ns, char* out, std::size_t out_len) {
    // Display-time offset for the server clock (EET: UTC+2 winter, UTC+3 in
    // DST). Internal timestamps stay UTC ns; only the rendered string shifts.
    const std::time_t base = static_cast<std::time_t>(ns / 1000000000ULL);
    const std::int64_t ms =
        static_cast<std::int64_t>((ns % 1000000000ULL) / 1000000ULL);
    const int off = g_display_offset_min;
    const char* zone = g_display_offset_min == 180
                           ? "UTC+3"
                           : (g_display_offset_min == 120 ? "UTC+2" : "UTC");
    std::time_t secs = base;
    if (off != 0) secs += static_cast<std::time_t>(off) * 60;
    std::tm tmv{};
    gmtime_s(&tmv, &secs);
    std::snprintf(out, out_len,
                  "%04d-%02d-%02d %02d:%02d:%02d.%03lld %s",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
                  tmv.tm_min, tmv.tm_sec, static_cast<long long>(ms), zone);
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
    // Fase 7: captions render in the smaller semantic font so section headers
    // have visual hierarchy vs 17px body text.
    if (g_font_caption != nullptr) ImGui::PushFont(g_font_caption);
    hft::ui::theme::section_label(text, kColMutedFg);
    if (g_font_caption != nullptr) ImGui::PopFont();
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

// Destructive controls must be held, not clicked. ImGui::Button reports the
// release, so this draws the button and fires once while the mouse is still
// down after hold_s. A click shorter than hold_s returns false. The bottom
// three pixels are the hold-progress bar.
struct HoldButtonState {
    hft::Nanos started_ns = 0;
    bool       fired = false;
};

bool hold_button(const char* label, const ImVec2& size, float hold_s,
                 ImU32 base, ImU32 hover, ImU32 text) {
    static std::map<ImGuiID, HoldButtonState> states;

    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(base));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          ImGui::ColorConvertU32ToFloat4(hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                          ImGui::ColorConvertU32ToFloat4(hover));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(text));
    ImGui::Button(label, size);
    ImGui::PopStyleColor(4);

    const ImGuiID id = ImGui::GetItemID();
    bool fired = false;
    if (ImGui::IsItemActive()) {
        HoldButtonState& st = states[id];
        if (st.started_ns == 0) st.started_ns = hft::now_ns();
        const double elapsed =
            static_cast<double>(hft::now_ns() - st.started_ns);
        const double need = static_cast<double>(hold_s) * 1e9;
        const float progress = need > 0.0
            ? static_cast<float>((std::min)(1.0, elapsed / need)) : 1.0f;
        if (!st.fired && progress >= 1.0f) {
            st.fired = true;
            fired = true;
        }
        const ImVec2 mn = ImGui::GetItemRectMin();
        const ImVec2 mx = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(mn.x, mx.y - 3.0f),
            ImVec2(mn.x + (mx.x - mn.x) * progress, mx.y),
            IM_COL32(0xF8, 0xFA, 0xFC, 200));
    } else {
        states.erase(id);
    }
    return fired;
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

    const bool audible = a[0].col == kColNegative ||
                          a[0].col == kColWarnFg;
    if (!observer && g_sound_alerts && audible &&
        (g_last_beep_ns == 0 ||
         now_ns - g_last_beep_ns >= 5000000000ULL)) {
        g_last_beep_ns = now_ns;
        MessageBeep(MB_ICONWARNING);
    }

    ImGui::BeginChild("alerts", ImVec2(0, 30.0f * g_font_scale),
                      ImGuiChildFlags_Borders);
    ImGui::SetCursorPosY(6.0f * g_font_scale);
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

ImU32 audit_kind_color(std::uint32_t kind) {
    if (kind == hft::UiAudit_Reject || kind == hft::UiAudit_Revert)
        return kColNegative;
    if (kind == hft::UiAudit_Fill) return kColPositive;
    if (kind == hft::UiAudit_Hold || kind == hft::UiAudit_Skip)
        return kColWarnFg;
    if (kind == hft::UiAudit_Open || kind == hft::UiAudit_Pair)
        return kColInfo;
    return kColMutedFg;
}

// ----------------------------------------------------------------------------
// UI-P1 processor workspace: fixed-size history, rail and per-engine views
// ----------------------------------------------------------------------------
constexpr std::size_t kWsSamples = 2048; // 10 Hz -> ~205 s per engine

// Feed Speed Compare: one observation each time the newest fast or slow tick
// stamp changes. It is a skew sample from the shared receive clock, not a
// matched fill pair, so it is labelled UI-observed and never persisted.
constexpr std::size_t kWsFeedDeltas = 900;

struct WsFeedDelta {
    std::uint64_t ts_ns = 0;
    std::int64_t  fast_tick_ns = 0;
    std::int64_t  slow_tick_ns = 0;
    std::int64_t  delta_ns = 0;
};

struct WsPoint {
    std::uint64_t ts_ns = 0;
    std::int64_t  fast_px = 0;
    std::int64_t  slow_px = 0;
    std::int64_t  fast_ask_px = 0;
    std::int64_t  slow_ask_px = 0;
    std::int32_t  gap_x100 = 0;
    std::int32_t  fast_spread_pts = 0;
    std::int32_t  slow_spread_pts = 0;
};

struct WsHistory {
    char         name[16] = {};
    char         symbol[16] = {};
    WsPoint      p[kWsSamples]{};
    std::size_t  head = 0;  // next write slot
    std::size_t  count = 0;
    // Peaks observed while the UI was sampling this engine. Reset with the
    // ring, not by the engine, so a short spike stays readable.
    std::int32_t fast_tps_max_x10 = 0;
    std::int32_t slow_tps_max_x10 = 0;

    WsFeedDelta  fd[kWsFeedDeltas]{};
    std::size_t  fd_head = 0;
    std::size_t  fd_count = 0;
    std::int64_t last_fast_tick_ns = 0;
    std::int64_t last_slow_tick_ns = 0;

    const WsPoint& at(std::size_t k) const {
        return p[(head + kWsSamples - count + k) % kWsSamples];
    }
    const WsFeedDelta& delta_at(std::size_t k) const {
        return fd[(fd_head + kWsFeedDeltas - fd_count + k) %
                  kWsFeedDeltas];
    }
    void push(const WsPoint& v) {
        p[head] = v;
        head = (head + 1) % kWsSamples;
        if (count < kWsSamples) ++count;
    }
    void observe_delta(std::uint64_t ts, std::int64_t fast_tick_ns,
                       std::int64_t slow_tick_ns) {
        if (fast_tick_ns == last_fast_tick_ns &&
            slow_tick_ns == last_slow_tick_ns)
            return; // no new tick at either provider
        last_fast_tick_ns = fast_tick_ns;
        last_slow_tick_ns = slow_tick_ns;
        if (fast_tick_ns <= 0 || slow_tick_ns <= 0) return;
        fd[fd_head].ts_ns = ts;
        fd[fd_head].fast_tick_ns = fast_tick_ns;
        fd[fd_head].slow_tick_ns = slow_tick_ns;
        fd[fd_head].delta_ns = fast_tick_ns - slow_tick_ns;
        fd_head = (fd_head + 1) % kWsFeedDeltas;
        if (fd_count < kWsFeedDeltas) ++fd_count;
    }
    void reset() {
        head = 0;
        count = 0;
        name[0] = '\0';
        symbol[0] = '\0';
        fast_tps_max_x10 = 0;
        slow_tps_max_x10 = 0;
        fd_head = 0;
        fd_count = 0;
        last_fast_tick_ns = 0;
        last_slow_tick_ns = 0;
    }
};

enum WsView : int {
    WsView_Overview = 0,
    WsView_Chart    = 1,
    WsView_Orders   = 2,
    WsView_Log      = 3,
    WsView_Debug    = 4,
    WsView_Settings = 5,
    WsView_Schedule = 6, // S20
    WsView_Feed     = 7, // UI-P1 provider speed compare
    WsView_Discovery = 8, // UI-P1 trades discovery
};

struct WsState {
    int  view = WsView_Overview;
    int  span_sec = 60;
    bool hold = false;
    char filter[64] = {};
};

// S21: UI-only preferences. Persisted outside the repo (LOCALAPPDATA) so
// layout choices never become trading config or secrets.
struct UiOptions {
    int  preset = 0; // 0 Trade, 1 Analyse, 2 Debug, 3 Custom
    int  start_tab = 0;
    int  span_sec = 60;
    int  ws_view = WsView_Overview;
    char bt_config[512] = "config/cfix_multiasset_live.json";
    char bt_ticks[512] = "ticks";
    char trace_dir[512] = "state/trace";
    bool   bt_model_override = false;
    double bt_open_ms = 150.0;
    double bt_close_ms = 150.0;
    double bt_max_slip = 2.0;
    double bt_zero_slip = 0.0;
    int  font_scale = 100; // 100 / 125 / 150
    int  display_tz = 1;   // 0 = UTC, 1 = Server EET (UTC+2/+3, DST automatic)
    bool high_contrast = false;
    bool compact_density = false;
    bool hotkeys_enabled = true;
    bool sound_alerts = false;
    // Fase 4: show the "WHY BLOCKED" one-liner under the engine strip.
    bool debug_gate_summary = true;
    bool detach_chart = false;
    bool detach_orders = false;
    bool onboarding_seen = false;
};

struct BtTradeRow {
    std::uint64_t entry_ns = 0;
    std::uint64_t exit_ns = 0;
    std::int64_t  lots = 0;
    std::int64_t  entry_px = 0;
    std::int64_t  exit_px = 0;
    std::int64_t  points = 0;
    std::int64_t  venue = 0;
    double        pnl = 0.0;
    double        fees = 0.0;
    double        net = 0.0;
    std::string   symbol;
    std::string   side;
    std::string   engine;
    std::string   leg;
    std::string   reason;
};

struct BtReport {
    bool        summary_ok = false;
    bool        trades_ok = false;
    std::string status;
    std::vector<BtTradeRow> trades;
    std::vector<double> equity;
    double equity_max_dd = 0.0;
    double ticks = 0.0;
    double bad_ticks = 0.0;
    double trades_n = 0.0;
    double pairs = 0.0;
    double wins = 0.0;
    double win_rate = 0.0;
    double gross = 0.0;
    double fees = 0.0;
    double net = 0.0;
    double max_dd = 0.0;
    double sharpe = 0.0;
    double avg_points = 0.0;
    double open_positions = 0.0;
    double pending_entries = 0.0;
    double seed = 0.0;
    double latency_ms = 0.0;
    double close_latency_ms = 0.0;
    double slippage = 0.0;
    double max_slippage = 0.0;
    double zero_slip = 0.0;
    double fee_per_lot = 0.0;
    double commission = 0.0;
    double orphan_ms = 0.0;
};

struct BacktestRun {
    HANDLE        process = nullptr;
    std::uint32_t pid = 0;
    bool          running = false;
    DWORD        exit_code = 0;
    hft::Nanos    started_ns = 0;
    std::uint64_t read_bytes = 0;
    std::string   log_path;
    std::string   log;
    std::string   status;
};

// ML Lab (UI-only): cross-venue GATE model workflow. ml_alpha-as-entry is
// retired; ML is only a gate (<SYM>.ml_gate_model) on momentum/twoleg. The
// pipeline is: two venue CSVs -> align (pair CSV) -> train_pair.py ->
// models/<SYM>_pair.json -> attach as the gate. Runs offline as sibling
// processes; never touches the live bridge or engine config.
struct MlLabState {
    char symbol[24] = "EURUSD";
    char csv_a[512] = "ticks/EURUSDm.csv";       // venue A (fast / broker A)
    char csv_b[512] = "ticks/EURUSDcTrader.csv"; // venue B (slow / broker B)
    char pair_csv[512] = "ticks/EURUSD_pair.csv"; // aligned output
    char point[32] = "0.00001";
    int  horizon = 60;      // rows ahead for gap convergence
    int  min_converge = 2;  // points (before fee)
    double fee = 8.0;       // round-trip cost (points) added to threshold
    double l2 = 0.001;
    char out_model[512] = "models/EURUSD_pair.json";
    char align_exe[512] = "tools/align_streams.py";
    char train_exe[512] = "tools/train_pair.py";
    HANDLE process = nullptr;
    std::uint32_t pid = 0;
    bool  running = false;
    std::string status;
    std::string log_path;
    std::string log;
    // Dataset validation result of the chosen CSV (Import / validate button).
    std::string dataset_report;
    bool        dataset_ok = false;
};
MlLabState g_ml_lab;

WsHistory g_ws_hist[hft::kUiMetaMaxEngines];
hft::UiTradesBlob g_trades_blob;
// Strategy Trading: live Market Watch names per executor venue.
hft::UiSymbolsBlob g_symbols_blob;
bool               g_symbols_seen = false;
bool      g_trades_seen = false;
WsState   g_ws;
UiOptions g_opts;
BacktestRun g_bt;
bool      g_bt_follow = true;
int       g_ws_pending_view = -1;
std::string g_ws_trace_status;
std::string g_ws_orders_status;
std::vector<std::vector<std::string>> g_feed_rows;
std::string g_feed_rows_status;
std::vector<std::vector<std::string>> g_disc_rows;
std::string g_disc_rows_status;
std::string g_feed_export_status;
std::string g_disc_export_status;
BtReport g_bt_cur;
BtReport g_bt_base;
std::array<std::string, 64> g_bt_traces{};
std::array<bool, 64> g_bt_trace_pick{};
int         g_bt_trace_n = 0;
std::string g_bt_trace_status;
std::string g_bt_load_status;
std::string g_bt_cmp_status;
std::string g_bt_export_status;
bool        g_bt_baseline_tried = false;
char        g_bt_filter[64] = {};
bool        g_help_open = false;
bool        g_cmd_palette_open = false;
bool        g_cmd_palette_focus = false;
bool        g_first_run_launch = false;
int         g_ws_sel = 0;
std::string g_prefs_status;
hft::ui::ConnectionsPrefs g_conn_prefs;

ImGuiTabItemFlags ws_view_flags(int view) {
    return g_ws_pending_view == view ? ImGuiTabItemFlags_SetSelected : 0;
}

std::string ui_state_dir() {
    const char* base = std::getenv("LOCALAPPDATA");
    if (base == nullptr || base[0] == '\0') base = std::getenv("APPDATA");
    std::string dir = base != nullptr && base[0] != '\0' ? base : ".";
    dir += "\\hft-platform";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::string ui_prefs_path() { return ui_state_dir() + "\\ui_prefs.ini"; }
std::string symbols_cache_path() {
    return ui_state_dir() + "\\symbol_cache.txt";
}

// The engine is the only source of a venue's Market Watch names. Persisting
// the last answer lets the Strategy panel still show a populated dropdown
// when the UI runs without an engine; the picker labels it LAST SEEN and the
// engine never reads this cache.
// Format: USM1|<venue>|<complete>|<count>|<name>,<name>,...
// Wire symbol names cannot contain ',' or '|', so the list needs no quoting.
bool load_symbols_cache(hft::UiSymbolsBlob& out) {
    std::ifstream in(symbols_cache_path());
    if (!in) return false;
    hft::UiSymbolsBlob blob{};
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("USM1|", 0) != 0) continue;
        if (blob.venue_count >= hft::kUiSymbolVenues) break;
        const auto f1 = line.find('|', 5);
        if (f1 == std::string::npos) continue;
        const auto f2 = line.find('|', f1 + 1);
        if (f2 == std::string::npos) continue;
        const auto f3 = line.find('|', f2 + 1);
        if (f3 == std::string::npos) continue;
        const std::string venue_text = line.substr(5, f1 - 5);
        const std::string complete_text = line.substr(f1 + 1, f2 - f1 - 1);
        const std::string names_text = f3 + 1 < line.size()
                                           ? line.substr(f3 + 1)
                                           : std::string();
        char* end = nullptr;
        const unsigned long venue = std::strtoul(venue_text.c_str(), &end, 10);
        if (end == nullptr || *end != '\0' || venue == 0 || venue > 0xFFFFFFFFUL)
            continue;
        hft::UiSymbolVenue& row = blob.venues[blob.venue_count++];
        row = hft::UiSymbolVenue{};
        row.venue_id = static_cast<std::uint32_t>(venue);
        row.complete = complete_text == "0" ? 0 : 1;
        std::size_t start = 0;
        while (start <= names_text.size() &&
               row.count < static_cast<std::int32_t>(hft::kUiSymbolsPerVenue)) {
            const std::size_t comma = names_text.find(',', start);
            const std::string name = names_text.substr(
                start, comma == std::string::npos ? std::string::npos
                                                  : comma - start);
            if (!name.empty()) {
                std::snprintf(row.names[row.count], hft::kUiSymbolNameLen, "%s",
                              name.c_str());
                ++row.count;
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    if (blob.venue_count == 0) return false;
    out = blob;
    return true;
}

bool save_symbols_cache(const hft::UiSymbolsBlob& blob) {
    std::ofstream out(symbols_cache_path(), std::ios::trunc);
    if (!out) return false;
    out << "USM1\n";
    for (std::uint32_t i = 0; i < blob.venue_count && i < hft::kUiSymbolVenues;
         ++i) {
        const auto& row = blob.venues[i];
        out << "USM1|" << row.venue_id << '|' << (row.complete != 0 ? 1 : 0)
            << '|' << row.count << '|';
        for (std::int32_t j = 0; j < row.count; ++j) {
            if (j != 0) out << ',';
            out << row.names[j];
        }
        out << '\n';
    }
    return static_cast<bool>(out);
}
std::string bt_log_path() { return ui_state_dir() + "\\backtest_last.log"; }
std::string bt_work_dir() {
    static const std::string dir = []() {
        std::string d = ui_state_dir() + "\\backtest";
        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        return d;
    }();
    return dir;
}

std::string trim_cr(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n'))
        s.pop_back();
    return s;
}

int clamp_int(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

double clamp_double(double v, double lo, double hi) {
    if (!std::isfinite(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

std::string bt_number(double v);
std::string bt_summary_path();
bool save_ui_options(); // defined below; used by the tab-index migration

void load_ui_options() {
    std::ifstream in(ui_prefs_path());
    if (!in) {
        g_first_run_launch = true;
        g_prefs_status = "defaults (no preferences file yet)";
        return;
    }
    std::string line;
    bool tabs_v2 = false;
    bool tabs_v3 = false;
    bool tabs_v4 = false;
    while (std::getline(in, line)) {
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim_cr(line.substr(0, eq));
        const std::string val = trim_cr(line.substr(eq + 1));
        if (key == "preset") g_opts.preset = clamp_int(std::atoi(val.c_str()), 0, 3);
        else if (key == "start_tab")
            g_opts.start_tab = clamp_int(std::atoi(val.c_str()), 0, 8);
        else if (key == "span_sec") {
            const int span = std::atoi(val.c_str());
            g_opts.span_sec =
                (span == 30 || span == 60 || span == 120) ? span : 60;
        } else if (key == "ws_view")
            g_opts.ws_view = clamp_int(std::atoi(val.c_str()), 0, 8);
        else if (key == "strategy")
            g_conn_prefs.strategy =
                clamp_int(std::atoi(val.c_str()), 0, 1);
        else if (key == "mt5_profile_a") g_conn_prefs.mt5_profile_a = val;
        else if (key == "mt5_profile_b") g_conn_prefs.mt5_profile_b = val;
        else if (key == "ctrade_profile") g_conn_prefs.ctrade_profile = val;
        else if (key == "engine_cfg_one") g_conn_prefs.engine_cfg_one = val;
        else if (key == "engine_cfg_two") g_conn_prefs.engine_cfg_two = val;
        else if (key == "exec_kind_a")
            g_conn_prefs.exec_kind_a = clamp_int(std::atoi(val.c_str()), 0, 1);
        else if (key == "exec_kind_b")
            g_conn_prefs.exec_kind_b = clamp_int(std::atoi(val.c_str()), 0, 1);
        else if (key == "mt4_profile_a") g_conn_prefs.mt4_profile_a = val;
        else if (key == "mt4_profile_b") g_conn_prefs.mt4_profile_b = val;
        else if (key == "symbol") g_conn_prefs.symbol = val;
        else if (key == "wire_a") g_conn_prefs.wire_a = val;
        else if (key == "wire_b") g_conn_prefs.wire_b = val;
        else if (key == "wire_base")
            g_conn_prefs.wire_base_symbol = val;
            else if (key == "tabs_v2")
                tabs_v2 = std::atoi(val.c_str()) != 0;
            else if (key == "tabs_v3")
                tabs_v3 = std::atoi(val.c_str()) != 0;
            else if (key == "tabs_v4")
                tabs_v4 = std::atoi(val.c_str()) != 0;
        else if (key == "bt_config") std::snprintf(g_opts.bt_config,
                              sizeof(g_opts.bt_config), "%s", val.c_str());
        else if (key == "bt_ticks") std::snprintf(g_opts.bt_ticks, sizeof(g_opts.bt_ticks),
                                                  "%s", val.c_str());
        else if (key == "trace_dir") std::snprintf(g_opts.trace_dir,
                              sizeof(g_opts.trace_dir), "%s", val.c_str());
        else if (key == "bt_model_override")
            g_opts.bt_model_override = std::atoi(val.c_str()) != 0;
        else if (key == "bt_open_ms")
            g_opts.bt_open_ms = clamp_double(
                std::strtod(val.c_str(), nullptr), 0.0, 3600000.0);
        else if (key == "bt_close_ms")
            g_opts.bt_close_ms = clamp_double(
                std::strtod(val.c_str(), nullptr), 0.0, 3600000.0);
        else if (key == "bt_max_slip")
            g_opts.bt_max_slip = clamp_double(
                std::strtod(val.c_str(), nullptr), 0.0, 9.0e15);
            else if (key == "bt_zero_slip")
                g_opts.bt_zero_slip = clamp_double(
                    std::strtod(val.c_str(), nullptr), 0.0, 100.0);
            else if (key == "ml_symbol")
                std::snprintf(g_ml_lab.symbol, sizeof(g_ml_lab.symbol), "%s",
                              val.c_str());
            else if (key == "ml_csv_a")
                std::snprintf(g_ml_lab.csv_a, sizeof(g_ml_lab.csv_a), "%s",
                              val.c_str());
            else if (key == "ml_csv_b")
                std::snprintf(g_ml_lab.csv_b, sizeof(g_ml_lab.csv_b), "%s",
                              val.c_str());
            else if (key == "ml_pair_csv")
                std::snprintf(g_ml_lab.pair_csv, sizeof(g_ml_lab.pair_csv),
                              "%s", val.c_str());
            else if (key == "ml_point")
                std::snprintf(g_ml_lab.point, sizeof(g_ml_lab.point), "%s",
                              val.c_str());
            else if (key == "ml_horizon")
                g_ml_lab.horizon = clamp_int(std::atoi(val.c_str()), 1, 10000);
            else if (key == "ml_l2")
                g_ml_lab.l2 = clamp_double(
                    std::strtod(val.c_str(), nullptr), 0.0, 1.0e6);
            else if (key == "ml_min_converge")
                g_ml_lab.min_converge = clamp_int(std::atoi(val.c_str()), 0,
                                                  1e6);
            else if (key == "ml_fee")
                g_ml_lab.fee = clamp_double(
                    std::strtod(val.c_str(), nullptr), 0.0, 1.0e6);
            else if (key == "ml_out")
                std::snprintf(g_ml_lab.out_model,
                              sizeof(g_ml_lab.out_model), "%s",
                              val.c_str());
            else if (key == "font_scale") {
            const int s = std::atoi(val.c_str());
            g_opts.font_scale =
                (s == 100 || s == 125 || s == 150) ? s : 100;
        } else if (key == "display_tz")
            g_opts.display_tz = std::atoi(val.c_str()) != 0 ? 1 : 0;
        else if (key == "high_contrast")
            g_opts.high_contrast = std::atoi(val.c_str()) != 0;
        else if (key == "compact_density")
            g_opts.compact_density = std::atoi(val.c_str()) != 0;
        else if (key == "hotkeys_enabled")
            g_opts.hotkeys_enabled = std::atoi(val.c_str()) != 0;
        else if (key == "sound_alerts")
            g_opts.sound_alerts = std::atoi(val.c_str()) != 0;
        else if (key == "debug_gate_summary")
            g_opts.debug_gate_summary = std::atoi(val.c_str()) != 0;
        else if (key == "detach_chart")
            g_opts.detach_chart = std::atoi(val.c_str()) != 0;
        else if (key == "detach_orders")
            g_opts.detach_orders = std::atoi(val.c_str()) != 0;
        else if (key == "onboarding_seen")
            g_opts.onboarding_seen = std::atoi(val.c_str()) != 0;
    }
    // Tab order evolved twice: Strategy Trading inserted (v2) and ML Lab
    // inserted before Workspace (v3). Remap persisted indices once per step so
    // a returning operator lands on the tab they expect. Persist immediately so
    // the one-time shift cannot re-apply on every launch.
    bool migrated = false;
    if (!tabs_v2 && g_opts.start_tab >= 3 && g_opts.start_tab <= 6) {
        g_opts.start_tab += 1;
        migrated = true;
    }
    // v3: ML Lab inserted at index 6, shifting Workspace->7 and Options->8.
    if (tabs_v2 && !tabs_v3 && g_opts.start_tab >= 6) {
        g_opts.start_tab += 1;
        migrated = true;
    }
    // v4: navigation regrouped into 5 workspaces. The underlying tab INDICES
    // (0..8) are intentionally unchanged, so no start_tab remap is required;
    // stamp tabs_v4 purely to record that the new nav has been seen (keeps the
    // versioned-migration precedent and prevents future double-shifts).
    if (tabs_v3 && !tabs_v4) migrated = true;
    g_opts.start_tab = clamp_int(g_opts.start_tab, 0, 8);
    if (migrated) save_ui_options(); // stamps tabs_v2/v3 so it runs once
    g_ws.span_sec = g_opts.span_sec;
    g_ws.view = g_opts.ws_view;
    g_prefs_status = "loaded " + ui_prefs_path();
}

bool save_ui_options() {
    g_opts.span_sec = g_ws.span_sec;
    std::ofstream out(ui_prefs_path(), std::ios::trunc);
    if (!out) {
        g_prefs_status = "save failed: " + ui_prefs_path();
        return false;
    }
    out << "preset=" << g_opts.preset << "\n";
    out << "start_tab=" << g_opts.start_tab << "\n";
    out << "span_sec=" << g_opts.span_sec << "\n";
    out << "ws_view=" << g_opts.ws_view << "\n";
    out << "strategy=" << g_conn_prefs.strategy << "\n";
    out << "mt5_profile_a=" << g_conn_prefs.mt5_profile_a << "\n";
    out << "mt5_profile_b=" << g_conn_prefs.mt5_profile_b << "\n";
    out << "ctrade_profile=" << g_conn_prefs.ctrade_profile << "\n";
    out << "engine_cfg_one=" << g_conn_prefs.engine_cfg_one << "\n";
    out << "engine_cfg_two=" << g_conn_prefs.engine_cfg_two << "\n";
    out << "exec_kind_a=" << g_conn_prefs.exec_kind_a << "\n";
    out << "exec_kind_b=" << g_conn_prefs.exec_kind_b << "\n";
    out << "mt4_profile_a=" << g_conn_prefs.mt4_profile_a << "\n";
    out << "mt4_profile_b=" << g_conn_prefs.mt4_profile_b << "\n";
    out << "symbol=" << g_conn_prefs.symbol << "\n";
    out << "wire_a=" << g_conn_prefs.wire_a << "\n";
    out << "wire_b=" << g_conn_prefs.wire_b << "\n";
    out << "wire_base=" << g_conn_prefs.wire_base_symbol << "\n";
    out << "tabs_v2=1\n";
    out << "tabs_v3=1\n";
    out << "tabs_v4=1\n";
    out << "bt_config=" << g_opts.bt_config << "\n";
    out << "bt_ticks=" << g_opts.bt_ticks << "\n";
    out << "trace_dir=" << g_opts.trace_dir << "\n";
    out << "bt_model_override=" << (g_opts.bt_model_override ? 1 : 0)
        << "\n";
    out << "bt_open_ms=" << bt_number(g_opts.bt_open_ms) << "\n";
    out << "bt_close_ms=" << bt_number(g_opts.bt_close_ms) << "\n";
    out << "bt_max_slip=" << bt_number(g_opts.bt_max_slip) << "\n";
    out << "bt_zero_slip=" << bt_number(g_opts.bt_zero_slip) << "\n";
    // ML Lab inputs (UI-only) so a training setup survives a restart.
    out << "ml_symbol=" << g_ml_lab.symbol << "\n";
    out << "ml_csv_a=" << g_ml_lab.csv_a << "\n";
    out << "ml_csv_b=" << g_ml_lab.csv_b << "\n";
    out << "ml_pair_csv=" << g_ml_lab.pair_csv << "\n";
    out << "ml_point=" << g_ml_lab.point << "\n";
    out << "ml_horizon=" << g_ml_lab.horizon << "\n";
    out << "ml_min_converge=" << g_ml_lab.min_converge << "\n";
    out << "ml_fee=" << bt_number(g_ml_lab.fee) << "\n";
    out << "ml_l2=" << bt_number(g_ml_lab.l2) << "\n";
    out << "ml_out=" << g_ml_lab.out_model << "\n";
    out << "font_scale=" << g_opts.font_scale << "\n";
    out << "display_tz=" << g_opts.display_tz << "\n";
    out << "high_contrast=" << (g_opts.high_contrast ? 1 : 0) << "\n";
    out << "compact_density=" << (g_opts.compact_density ? 1 : 0) << "\n";
    out << "hotkeys_enabled=" << (g_opts.hotkeys_enabled ? 1 : 0) << "\n";
    out << "sound_alerts=" << (g_opts.sound_alerts ? 1 : 0) << "\n";
    out << "debug_gate_summary=" << (g_opts.debug_gate_summary ? 1 : 0) << "\n";
    out << "detach_chart=" << (g_opts.detach_chart ? 1 : 0) << "\n";
    out << "detach_orders=" << (g_opts.detach_orders ? 1 : 0) << "\n";
    out << "onboarding_seen=" << (g_opts.onboarding_seen ? 1 : 0) << "\n";
    g_prefs_status = "saved " + ui_prefs_path();
    return true;
}

void apply_ui_preset(int preset, int& nav_tab) {
    g_opts.preset = preset;
    if (preset == 0) { // Trade: orders/processors at a glance
        g_opts.start_tab = 1;
        g_opts.ws_view = WsView_Overview;
        g_ws.span_sec = 30;
        g_ws_pending_view = WsView_Overview;
        nav_tab = 1;
    } else if (preset == 1) { // Analyse: price + gap history
        g_opts.start_tab = 7;
        g_opts.ws_view = WsView_Chart;
        g_ws.span_sec = 120;
        g_ws_pending_view = WsView_Chart;
        nav_tab = 7;
    } else if (preset == 2) { // Debug: feeds, guards, identity
        g_opts.start_tab = 7;
        g_opts.ws_view = WsView_Debug;
        g_ws.span_sec = 60;
        g_ws_pending_view = WsView_Debug;
        nav_tab = 7;
    }
    save_ui_options();
}

void bt_append_log() {
    if (g_bt.log_path.empty()) return;
    std::ifstream in(g_bt.log_path, std::ios::binary);
    if (!in) return;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) return;
    if (static_cast<std::uint64_t>(size) < g_bt.read_bytes)
        g_bt.read_bytes = 0; // truncated/rotated: re-read from start
    in.seekg(static_cast<std::streamoff>(g_bt.read_bytes));
    char buf[8192];
    std::uint64_t got = 0;
    while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
        const std::streamsize n = in.gcount();
        if (n <= 0) break;
        g_bt.log.append(buf, static_cast<std::size_t>(n));
        got += static_cast<std::uint64_t>(n);
        if (n < static_cast<std::streamsize>(sizeof(buf))) break;
    }
    g_bt.read_bytes += got;
    constexpr std::size_t kMaxLog = 192 * 1024;
    if (g_bt.log.size() > kMaxLog) {
        const std::size_t cut = g_bt.log.size() - kMaxLog;
        g_bt.log.erase(0, cut);
        g_bt.log.insert(0, "[... earlier output trimmed ...]\n");
    }
}

void bt_poll() {
    if (g_bt.process == nullptr) return;
    bt_append_log();
    const DWORD wr = WaitForSingleObject(g_bt.process, 0);
    if (wr == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(g_bt.process, &code);
        g_bt.exit_code = code;
        CloseHandle(g_bt.process);
        g_bt.process = nullptr;
        g_bt.running = false;
        g_bt.status = code == 0 ? "completed (exit 0)"
                                : "failed (exit " + std::to_string(code) + ")";
        bt_append_log();
    }
}

std::string quote_arg(const std::string& v) {
    std::string out = "\"";
    for (char c : v) {
        if (c == '"') out += "\\\"";
        else out += c;
    }
    out += '"';
    return out;
}

// ---- ML Lab (UI-only orchestration of the offline trainer) ------------------
// The trainer is a sibling process exactly like the backtester: separate exe,
// no live bridge, no order path. It writes an artefact under models/; it never
// edits engine config. Log + status live in the UI prefs/state dir.
std::string trim_ws(std::string s);

// Resolve a path relative to the repo root. The UI exe sits in <root>/build_*/
// Release, so walk up until a directory containing "tools" is found.
std::string ml_repo_root() {
    std::error_code ec;
    std::filesystem::path here = std::filesystem::current_path(ec);
    for (int i = 0; i < 6 && !here.empty(); ++i) {
        if (std::filesystem::is_directory(here / "tools", ec) &&
            std::filesystem::is_directory(here / "config", ec))
            return here.string();
        if (!here.has_parent_path()) break;
        here = here.parent_path();
    }
    return std::filesystem::current_path(ec).string();
}

std::string ml_repo_path(const std::string& rel) {
    std::error_code ec;
    if (std::filesystem::path(rel).is_absolute()) return rel;
    return (std::filesystem::path(ml_repo_root()) / rel).string();
}

std::string ml_lab_log_path() {
    return ui_state_dir() + "\\ml_lab_last.log";
}

void ml_lab_append_log() {
    if (g_ml_lab.log_path.empty()) return;
    std::ifstream in(g_ml_lab.log_path, std::ios::binary);
    if (!in) return;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= 0) return;
    in.seekg(0);
    std::string all((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
    constexpr std::size_t kMax = 128 * 1024;
    if (all.size() > kMax) {
        all.erase(0, all.size() - kMax);
        all.insert(0, "[... earlier output trimmed ...]\n");
    }
    g_ml_lab.log = std::move(all);
}

void ml_lab_poll() {
    if (g_ml_lab.process == nullptr) return;
    ml_lab_append_log();
    const DWORD wr = WaitForSingleObject(g_ml_lab.process, 0);
    if (wr == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(g_ml_lab.process, &code);
        CloseHandle(g_ml_lab.process);
        g_ml_lab.process = nullptr;
        g_ml_lab.running = false;
        g_ml_lab.status = code == 0 ? "done (exit 0)"
                                    : "process failed (exit " +
                                          std::to_string(code) + ")";
        ml_lab_append_log();
    }
}

// Validate the inputs before spawning (mirrors bt_paths_ok's fail-fast style).
bool ml_lab_inputs_ok(std::string& err) {
    const std::string sym = trim_ws(g_ml_lab.symbol);
    if (sym.empty()) { err = "symbol is empty"; return false; }
    const std::string pair = ml_repo_path(trim_ws(g_ml_lab.pair_csv));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(pair, ec)) {
        err = "pair CSV not found (" + pair + "); run Align first";
        return false;
    }
    char* end = nullptr;
    const double pt = std::strtod(g_ml_lab.point, &end);
    if (end == g_ml_lab.point || !(pt > 0.0)) {
        err = "point must be a positive number";
        return false;
    }
    if (g_ml_lab.horizon < 1 || g_ml_lab.horizon > 10000) {
        err = "horizon must be 1..10000"; return false;
    }
    if (g_ml_lab.min_converge < 0) {
        err = "min converge must be >= 0"; return false;
    }
    if (g_ml_lab.fee < 0) { err = "fee must be >= 0"; return false; }
    if (!(g_ml_lab.l2 >= 0.0)) { err = "l2 must be >= 0"; return false; }
    return true;
}

// Validate the chosen tick CSV before training: header, row count, symbol
// match, and the time span. Reports provenance honestly — a tick CSV exported
// from MT5 CopyTicksRange contains only what the broker actually stored; a
// tiny file means little real history, not an error to paper over.
void ml_lab_validate_dataset() {
    g_ml_lab.dataset_report.clear();
    g_ml_lab.dataset_ok = false;
    const std::string path = ml_repo_path(trim_ws(g_ml_lab.pair_csv));
    std::ifstream in(path);
    if (!in) {
        g_ml_lab.dataset_report = "cannot open pair CSV: " + path;
        return;
    }
    std::string header;
    std::getline(in, header);
    if (header.find("bid_a") == std::string::npos ||
        header.find("ask_a") == std::string::npos ||
        header.find("bid_b") == std::string::npos ||
        header.find("ask_b") == std::string::npos) {
        g_ml_lab.dataset_report =
            "not a PAIR csv (need bid_a,ask_a,bid_b,ask_b). Run Align first. "
            "Header: " + header;
        return;
    }
    std::string line;
    std::uint64_t rows = 0, bad = 0;
    double first_ns = -1.0, last_ns = -1.0;
    bool monotonic = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        const std::size_t c1 = line.find(',');
        if (c1 == std::string::npos) { ++bad; continue; }
        char* e = nullptr;
        const double t = std::strtod(line.substr(0, c1).c_str(), &e);
        if (e == nullptr || *e != '\0') { ++bad; continue; }
        if (first_ns < 0.0) first_ns = t;
        if (last_ns >= 0.0 && t < last_ns) monotonic = false;
        last_ns = t;
        ++rows;
    }
    if (rows == 0) {
        g_ml_lab.dataset_report = "pair CSV has no usable rows" +
                                  (bad ? " (" + std::to_string(bad) + " bad)"
                                       : std::string());
        return;
    }
    const double span_s = (last_ns - first_ns) / 1e9;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%llu paired rows, span %.1f h%s",
                  static_cast<unsigned long long>(rows), span_s / 3600.0,
                  monotonic ? "" : ", WARNING time not monotonic");
    g_ml_lab.dataset_report = buf;
    if (rows < 5000) {
        g_ml_lab.dataset_report +=
            "  [thin pair: widen the align window for reliable training]";
    }
    g_ml_lab.dataset_ok = (rows >= 5000);
}

bool ml_lab_spawn(const std::string& py, const std::string& args,
                  const char* what) {
    if (g_ml_lab.process != nullptr) {
        g_ml_lab.status = "a process is already active";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(py, ec)) {
        g_ml_lab.status = std::string(what) + " script not found: " + py;
        return false;
    }
    std::string cmd = "python " + quote_arg(py) + " " + args;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    const std::string lp = ml_lab_log_path();
    HANDLE logh = CreateFileA(lp.c_str(), GENERIC_WRITE | GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logh == INVALID_HANDLE_VALUE) {
        g_ml_lab.status = "cannot create log file";
        return false;
    }
    HANDLE nulh = CreateFileA("NUL", GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              OPEN_EXISTING, 0, nullptr);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nulh;
    si.hStdOutput = logh;
    si.hStdError = logh;
    PROCESS_INFORMATION pi{};
    std::vector<char> mut(cmd.begin(), cmd.end());
    mut.push_back('\0');
    const std::string work = ml_repo_root();
    const BOOL ok = CreateProcessA(nullptr, mut.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, work.c_str(), &si,
                                   &pi);
    CloseHandle(logh);
    if (nulh != INVALID_HANDLE_VALUE) CloseHandle(nulh);
    if (ok == FALSE) {
        g_ml_lab.status = std::string(what) + " launch failed (err " +
                          std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    g_ml_lab.process = pi.hProcess;
    g_ml_lab.pid = pi.dwProcessId;
    g_ml_lab.running = true;
    g_ml_lab.log_path = lp;
    g_ml_lab.log.clear();
    g_ml_lab.status = std::string(what) + " running";
    return true;
}

void ml_lab_align() {
    const std::string py = ml_repo_path(trim_ws(g_ml_lab.align_exe));
    const std::string a = ml_repo_path(trim_ws(g_ml_lab.csv_a));
    const std::string b = ml_repo_path(trim_ws(g_ml_lab.csv_b));
    const std::string out = ml_repo_path(trim_ws(g_ml_lab.pair_csv));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(a, ec) ||
        !std::filesystem::is_regular_file(b, ec)) {
        g_ml_lab.status = "venue A/B CSV missing";
        return;
    }
    std::string args = quote_arg(a) + " " + quote_arg(b) + " --out " +
                       quote_arg(out) + " --symbol " +
                       quote_arg(trim_ws(g_ml_lab.symbol));
    ml_lab_spawn(py, args, "Align");
}

void ml_lab_start() {
    std::string err;
    if (!ml_lab_inputs_ok(err)) { g_ml_lab.status = err; return; }
    const std::string py = ml_repo_path(trim_ws(g_ml_lab.train_exe));
    const std::string pair = ml_repo_path(trim_ws(g_ml_lab.pair_csv));
    const std::string out = ml_repo_path(trim_ws(g_ml_lab.out_model));
    char hor[24], mc[32], fee[32], l2[32];
    std::snprintf(hor, sizeof(hor), "%d", g_ml_lab.horizon);
    std::snprintf(mc, sizeof(mc), "%.6g", static_cast<double>(g_ml_lab.min_converge));
    std::snprintf(fee, sizeof(fee), "%.6g", g_ml_lab.fee);
    std::snprintf(l2, sizeof(l2), "%.6g", g_ml_lab.l2);
    std::string args = quote_arg(pair)
        + " --point " + quote_arg(trim_ws(g_ml_lab.point))
        + " --horizon " + std::string(hor)
        + " --min-converge-points " + std::string(mc)
        + " --fee-points " + std::string(fee)
        + " --l2 " + std::string(l2)
        + " --out " + quote_arg(out);
    ml_lab_spawn(py, args, "Train");
}

void bt_stop() {
    if (g_bt.process == nullptr) return;
    if (g_bt.running) {
        TerminateProcess(g_bt.process, 1);
        WaitForSingleObject(g_bt.process, 2000);
        g_bt.running = false;
        g_bt.status = "stopped by operator";
        bt_append_log();
        g_bt.log += "\n[UI] backtest process terminated by operator\n";
    }
    CloseHandle(g_bt.process);
    g_bt.process = nullptr;
}

bool bt_paths_ok(const std::string& cfg, const std::string& ticks,
                 std::string& err) {
    std::error_code ec;
    if (cfg.empty() || !std::filesystem::is_regular_file(cfg, ec)) {
        err = "config file not found: " + cfg;
        return false;
    }
    if (ticks.empty()) {
        err = "tick file list is empty";
        return false;
    }
    bool any = false;
    std::size_t start = 0;
    while (start <= ticks.size()) {
        const std::size_t semi = ticks.find(';', start);
        std::string item = trim_cr(ticks.substr(start,
            semi == std::string::npos ? std::string::npos : semi - start));
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
            item.erase(item.begin());
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
            item.pop_back();
        if (!item.empty()) {
            std::error_code item_ec;
            const bool regular =
                std::filesystem::is_regular_file(item, item_ec);
            if (!regular) item_ec.clear();
            const bool directory =
                !regular && std::filesystem::is_directory(item, item_ec);
            if (!regular && !directory) {
                err = "tick input not found: " + item;
                return false;
            }
            any = true;
        }
        if (semi == std::string::npos) break;
        start = semi + 1;
    }
    if (!any) {
        err = "no .tfx/.ticks input in the list";
        return false;
    }
    return true;
}

std::string trim_ws(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' ||
                          s.front() == '\r' || s.front() == '\n'))
        s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' ||
                         s.back() == '\r' || s.back() == '\n'))
        s.pop_back();
    return s;
}

const char* schedule_state_label(std::int32_t state) {
    switch (state) {
        case 0: return "DISABLED";
        case 1: return "OPEN";
        case 2: return "CLOSED";
        case 3: return "NEWS BLACKOUT";
        case 4: return "INVALID";
        case 5: return "HOLIDAY";
        default: return "UNKNOWN";
    }
}

ImU32 schedule_state_color(std::int32_t state) {
    switch (state) {
        case 1: return kColPositive;
        case 3: return kColWarnFg;
        case 5: return kColWarnFg;
        case 4: return kColNegative;
        default: return kColMutedFg;
    }
}

// S22: launch hft_backtest as a separate, hidden process with stdout/stderr
// redirected to a file. No UI bridge namespace, no second hft_mvp.
std::string bt_command_ticks();

void bt_start() {
    if (g_bt.process != nullptr) {
        g_bt.status = "a backtest process is already active";
        return;
    }
    char exe_path[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exe_path, MAX_PATH) == 0) {
        g_bt.status = "cannot resolve hft_ui.exe path";
        return;
    }
    const std::filesystem::path ui_dir =
        std::filesystem::path(exe_path).parent_path();
    const std::filesystem::path bt_exe = ui_dir / "hft_backtest.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(bt_exe, ec)) {
        g_bt.status = "hft_backtest.exe not found next to this UI build";
        return;
    }
    const std::string cfg = trim_ws(g_opts.bt_config);
    std::string ticks = bt_command_ticks();
    if (g_opts.bt_model_override) {
        if (g_opts.bt_open_ms < 0.0 || g_opts.bt_open_ms > 3600000.0 ||
            g_opts.bt_close_ms < 0.0 || g_opts.bt_close_ms > 3600000.0) {
        g_bt.status = "model override: open/close ms must be 0..3600000";
            return;
        }
        if (g_opts.bt_max_slip < 0.0 || g_opts.bt_max_slip > 9.0e15) {
            g_bt.status = "model override: max slip must be >= 0";
            return;
        }
        if (g_opts.bt_zero_slip < 0.0 || g_opts.bt_zero_slip > 100.0) {
            g_bt.status = "model override: zero-slip pct must be 0..100";
            return;
        }
    }
    std::string err;
    if (!bt_paths_ok(cfg, ticks, err)) {
        g_bt.status = err;
        return;
    }

    std::string cmd = quote_arg(bt_exe.string());
    std::error_code ae;
    const auto cfg_abs = std::filesystem::absolute(cfg, ae);
    cmd += " " + quote_arg(ae ? cfg : cfg_abs.string());
    if (g_opts.bt_model_override) {
        char on[48], cn[48], ms[48], zs[48];
        std::snprintf(on, sizeof(on), "%.6f", g_opts.bt_open_ms);
        std::snprintf(cn, sizeof(cn), "%.6f", g_opts.bt_close_ms);
        std::snprintf(ms, sizeof(ms), "%.6f", g_opts.bt_max_slip);
        std::snprintf(zs, sizeof(zs), "%.6f", g_opts.bt_zero_slip);
        cmd += " --open-ms ";  cmd += on;
        cmd += " --close-ms "; cmd += cn;
        cmd += " --max-slip "; cmd += ms;
        cmd += " --zero-slip-pct "; cmd += zs;
    }
    std::size_t start = 0;
    while (start <= ticks.size()) {
        const std::size_t semi = ticks.find(';', start);
        const std::string item = trim_ws(ticks.substr(
            start, semi == std::string::npos ? std::string::npos
                                             : semi - start));
        if (!item.empty()) {
            std::error_code ie;
            const auto item_abs = std::filesystem::absolute(item, ie);
            cmd += " " + quote_arg(ie ? item : item_abs.string());
        }
        if (semi == std::string::npos) break;
        start = semi + 1;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    const std::string lp = bt_log_path();
    HANDLE logh = CreateFileA(lp.c_str(), GENERIC_WRITE | GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logh == INVALID_HANDLE_VALUE) {
        g_bt.status = "cannot create backtest log file";
        return;
    }
    HANDLE nulh = CreateFileA("NUL", GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              OPEN_EXISTING, 0, nullptr);
    if (nulh == INVALID_HANDLE_VALUE) {
        CloseHandle(logh);
        g_bt.status = "cannot open NUL input device";
        return;
    }

    const std::string header =
        "hft_ui isolated backtester\r\ncommand: " + cmd + "\r\n\r\n";
    DWORD written = 0;
    WriteFile(logh, header.data(), static_cast<DWORD>(header.size()), &written,
              nullptr);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nulh;
    si.hStdOutput = logh;
    si.hStdError = logh;
    PROCESS_INFORMATION pi{};
    std::vector<char> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back('\0');
    const std::string work = bt_work_dir();
    const BOOL ok = CreateProcessA(bt_exe.string().c_str(), mutable_cmd.data(),
                                   nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                   nullptr, work.c_str(), &si, &pi);
    CloseHandle(logh);
    CloseHandle(nulh);
    if (ok == FALSE) {
        const DWORD err_code = GetLastError();
        g_bt.status = "launch failed (error " + std::to_string(err_code) + ")";
        return;
    }
    CloseHandle(pi.hThread);
    g_bt.process = pi.hProcess;
    g_bt.pid = pi.dwProcessId;
    g_bt.running = true;
    g_bt.exit_code = 0;
    g_bt.started_ns = hft::now_ns();
    g_bt.read_bytes = 0;
    g_bt.log.clear();
    g_bt.log_path = lp;
    g_bt.status = "running (isolated)";
}

void ws_sample(const hft::UiMetaBlob& m, bool meta_fresh) {
    if (!meta_fresh || g_ws.hold || m.ts_ns == 0) return;
    for (std::uint32_t i = 0;
         i < m.engine_count && i < hft::kUiMetaMaxEngines; ++i) {
        const hft::UiEngineMeta& e = m.engines[i];
        if (e.name[0] == '\0') continue;
        WsHistory& h = g_ws_hist[i];
        if (std::strcmp(h.name, e.name) != 0 ||
            std::strcmp(h.symbol, e.symbol) != 0) {
            h.reset();
            std::snprintf(h.name, sizeof(h.name), "%s", e.name);
            std::snprintf(h.symbol, sizeof(h.symbol), "%s", e.symbol);
        }
        if (h.count > 0) {
            const WsPoint& last = h.at(h.count - 1);
            if (m.ts_ns <= last.ts_ns) continue;
            if (m.ts_ns - last.ts_ns < 100000000ULL) continue; // 10 Hz
        }
        WsPoint v{};
        v.ts_ns = m.ts_ns;
        v.fast_px = e.fast.bid_px;
        v.slow_px = e.slow.bid_px;
        v.fast_ask_px = e.fast.ask_px;
        v.slow_ask_px = e.slow.ask_px;
        v.gap_x100 = e.gap_x100;
        v.fast_spread_pts = e.fast.spread_pts;
        v.slow_spread_pts = e.slow.spread_pts;
        h.push(v);
        h.observe_delta(m.ts_ns, e.fast.last_tick_ns, e.slow.last_tick_ns);
        if (e.fast.tps_x10 > h.fast_tps_max_x10)
            h.fast_tps_max_x10 = e.fast.tps_x10;
        if (e.slow.tps_x10 > h.slow_tps_max_x10)
            h.slow_tps_max_x10 = e.slow.tps_x10;
    }
}

void ws_reset_all() {
    for (auto& h : g_ws_hist) h.reset();
    g_ws_trace_status.clear();
}

std::string ws_safe_tag(const char* text) {
    std::string out;
    if (text == nullptr) return out;
    for (const char* p = text; *p != '\0' && out.size() < 24; ++p) {
        const char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_')
            out.push_back(c);
        else
            out.push_back('_');
    }
    return out.empty() ? std::string("engine") : out;
}

std::string ws_save_trace(const WsHistory& h) {
    if (h.count == 0) return "trace not saved: no samples yet";
    const std::string dir = ui_state_dir() + "\\traces";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return "trace not saved: cannot create " + dir;
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                  st.wSecond);
    const std::string path =
        dir + "\\trace_" + ws_safe_tag(h.name) + "_" + stamp + ".csv";
    std::ofstream out(path, std::ios::trunc);
    if (!out) return "trace not saved: cannot open " + path;
    out << "utc,ts_ns,symbol,fast_bid_px,fast_ask_px,slow_bid_px,"
           "slow_ask_px,gap_x100,fast_spread_pts,slow_spread_pts\n";
    for (std::size_t k = 0; k < h.count; ++k) {
        const WsPoint& v = h.at(k);
        char utc[40];
        format_utc(v.ts_ns, utc, sizeof(utc));
        out << utc << ',' << v.ts_ns << ",\"" << h.symbol << "\","
            << v.fast_px << ',' << v.fast_ask_px << ',' << v.slow_px << ','
            << v.slow_ask_px << ',' << v.gap_x100 << ','
            << v.fast_spread_pts << ',' << v.slow_spread_pts << '\n';
    }
    if (!out) return "trace not saved: write failed " + path;
    return "saved " + std::to_string(h.count) + " samples -> " + path;
}

// Minimal CSV reader for the engine-owned S20 reports. These files are
// written by the engine, never modified here; the UI only reads them.
std::vector<std::string> parse_csv_line(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false;
    for (const char ch : line) {
        if (quoted) {
            if (ch == '"')
                quoted = false;
            else
                cur.push_back(ch);
        } else if (ch == '"') {
            quoted = true;
        } else if (ch == ',') {
            out.push_back(cur);
            cur.clear();
        } else if (ch != '\r') {
            cur.push_back(ch);
        }
    }
    out.push_back(cur);
    return out;
}

std::string trace_summary_path(const char* leaf) {
    std::string dir = trim_ws(g_opts.trace_dir);
    if (dir.empty()) dir = "state/trace";
    return (std::filesystem::path(dir) / leaf).string();
}

bool read_trace_csv(const char* leaf,
                    std::vector<std::vector<std::string>>& rows,
                    std::string& status, std::size_t max_rows) {
    const std::string path = trace_summary_path(leaf);
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        rows.clear();
        status = "not found: " + path;
        return false;
    }
    rows.clear();
    std::string line;
    while (std::getline(in, line) && rows.size() < max_rows) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        rows.push_back(parse_csv_line(line));
    }
    if (rows.empty()) {
        status = "empty: " + path;
        return false;
    }
    const std::size_t data_rows =
        rows.empty() ? 0 : static_cast<std::size_t>(rows.size() - 1);
    status = "loaded " + std::to_string(data_rows) +
             (data_rows == 1 ? " data row" : " data rows") +
             " + header: " + path;
    return true;
}

const char* proc_kind_text(int kind) {
    switch (kind) {
        case 1: return "OneLeg momentum";
        case 2: return "TwoLeg hedge";
        case 3: return "ML alpha";
        default: return "no processor";
    }
}

const char* engine_state_text(const hft::UiEngineMeta& e) {
    if (e.stopped) return "STOPPED";
    if (e.entries_paused) return "PAUSED";
    if (e.exec_blocked != 0 || e.slip_blocked != 0) return "GUARDED";
    return "RUNNING";
}

ImU32 engine_state_color(const hft::UiEngineMeta& e) {
    if (e.stopped) return kColIdle;
    if (e.entries_paused) return kColWarnFg;
    if (e.exec_blocked != 0 || e.slip_blocked != 0) return kColNegative;
    return kColPositive;
}

void draw_ws_rail(const hft::UiMetaBlob& m, bool meta_fresh, int& sel,
                  float width) {
    ImGui::BeginChild("ws_rail", ImVec2(width, 0), ImGuiChildFlags_Borders);
    ImGui::TextDisabled("PROCESSORS");
    ImGui::SameLine();
    ImGui::Text("%u", m.engine_count);
    if (!meta_fresh)
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                           "metadata stale");
    ImGui::Separator();

    if (m.engine_count == 0) {
        ImGui::TextDisabled("no processors reported");
        ImGui::EndChild();
        return;
    }
    if (sel < 0 || sel >= static_cast<int>(m.engine_count)) sel = 0;

    const float row_w = ImGui::GetContentRegionAvail().x;
    for (std::uint32_t i = 0; i < m.engine_count; ++i) {
        const hft::UiEngineMeta& e = m.engines[i];
        ImGui::PushID(static_cast<int>(i));
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const bool selected = sel == static_cast<int>(i);
        if (ImGui::Selectable("##engine", selected,
                              ImGuiSelectableFlags_None,
                              ImVec2(row_w, 66.0f * g_font_scale))) {
            sel = static_cast<int>(i);
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 state = meta_fresh ? engine_state_color(e) : kColIdle;
        const float pad_l = 11.0f * g_font_scale;
        const float pad_t = 14.0f * g_font_scale;
        dl->AddCircleFilled(ImVec2(pos.x + pad_l, pos.y + pad_t),
                            4.0f * g_font_scale, state);
        dl->AddCircle(ImVec2(pos.x + pad_l, pos.y + pad_t),
                      6.0f * g_font_scale, state);
        char line[96];
        std::snprintf(line, sizeof(line), "%s", e.name);
        const float text_x = pos.x + 23.0f * g_font_scale;
        dl->AddText(ImVec2(text_x, pos.y + 6.0f * g_font_scale),
                    kColForeground, line);
        const char* st = meta_fresh ? engine_state_text(e) : "STALE";
        dl->AddText(ImVec2(pos.x + row_w - ImGui::CalcTextSize(st).x -
                               5.0f * g_font_scale,
                           pos.y + 6.0f * g_font_scale),
                    state, st);
        std::snprintf(line, sizeof(line), "%s / %s", e.symbol, e.strategy);
        dl->AddText(ImVec2(text_x, pos.y + 25.0f * g_font_scale),
                    kColMutedFg, line);
        std::snprintf(line, sizeof(line),
                      "%s  %s  open %d  sig %llu", fmt_lots(e.net_lots).c_str(),
                      fmt_money_cents(e.realized_cents).c_str(),
                      e.open_positions,
                      static_cast<unsigned long long>(e.signals));
        dl->AddText(ImVec2(text_x, pos.y + 44.0f * g_font_scale),
                    kColMutedFg, line);
        ImGui::PopID();
        ImGui::Separator();
    }
    ImGui::TextDisabled("read-only workspace");
    ImGui::EndChild();
}

void format_utc_short(std::uint64_t ns, char* out, std::size_t out_len) {
    const std::time_t base = static_cast<std::time_t>(ns / 1000000000ULL);
    const std::int64_t ms =
        static_cast<std::int64_t>((ns % 1000000000ULL) / 1000000ULL);
    std::time_t secs = base;
    if (g_display_offset_min != 0)
        secs += static_cast<std::time_t>(g_display_offset_min) * 60;
    std::tm tmv{};
    gmtime_s(&tmv, &secs);
    std::snprintf(out, out_len, "%02d:%02d:%02d.%03lld", tmv.tm_hour,
                  tmv.tm_min, tmv.tm_sec, static_cast<long long>(ms));
}

// UI-P1 Datafeed Analyse: the average is computed over the samples that are
// still inside the selected chart window. The engine does not publish an EMA,
// so this stays an observation of what the bridge actually delivered.
struct WsFeedAgg {
    double        spread_avg = 0.0;
    std::uint32_t samples = 0;
    std::int32_t  tps_max_x10 = 0;
};

WsFeedAgg ws_feed_agg(const WsHistory& h, int span_sec, bool fast) {
    WsFeedAgg out{};
    out.tps_max_x10 = fast ? h.fast_tps_max_x10 : h.slow_tps_max_x10;
    if (h.count == 0) return out;
    const std::uint64_t span_ns =
        static_cast<std::uint64_t>(span_sec > 0 ? span_sec : 60) *
        1000000000ULL;
    const std::uint64_t last_ns = h.at(h.count - 1).ts_ns;
    const std::uint64_t cutoff = last_ns > span_ns ? last_ns - span_ns : 0;
    std::int64_t sum = 0;
    std::uint32_t n = 0;
    for (std::size_t k = 0; k < h.count; ++k) {
        const WsPoint& v = h.at(k);
        if (v.ts_ns < cutoff) continue;
        const std::int64_t bid = fast ? v.fast_px : v.slow_px;
        const std::int64_t ask = fast ? v.fast_ask_px : v.slow_ask_px;
        if (bid <= 0 || ask <= 0 || ask < bid) continue;
        const std::int32_t spr =
            fast ? v.fast_spread_pts : v.slow_spread_pts;
        if (spr < 0) continue;
        sum += spr;
        ++n;
    }
    if (n > 0) {
        out.spread_avg =
            static_cast<double>(sum) / static_cast<double>(n);
        out.samples = n;
    }
    return out;
}

bool draw_ws_overview(const hft::UiEngineMeta& e, const WsHistory& h,
                      const hft::UiInstanceBlobV3* tabs, bool tabs_ok,
                      std::uint64_t now_ns,
                      std::int64_t point_px, std::int32_t stale_ms) {
    bool open_processors = false;
    const WsFeedAgg fa = ws_feed_agg(h, g_ws.span_sec, true);
    const WsFeedAgg sa = ws_feed_agg(h, g_ws.span_sec, false);
    const int fast_state = feed_state_code(e.fast, now_ns, stale_ms);
    const int slow_state = feed_state_code(e.slow, now_ns, stale_ms);
    const ImU32 fast_col = fast_state == 2 ? kColInfo : feed_state_color(fast_state);
    const ImU32 slow_col = slow_state == 2 ? kColWarnFg : feed_state_color(slow_state);

    if (tabs_ok && tabs != nullptr) {
        char acct[256];
        std::snprintf(acct, sizeof(acct),
                      "ACCOUNT  equity est. $%.2f   balance (start) $%.2f   "
                      "session %+.2f $ / %+.2f pt",
                      tabs->account_equity,
                      tabs->account_equity - tabs->session_profit_currency,
                      tabs->session_profit_currency,
                      tabs->session_profit_points);
        ImGui::TextDisabled("%s", acct);
    } else {
        ImGui::TextDisabled("ACCOUNT  v3 off - equity and session P&L "
                            "unavailable");
    }

    if (ImGui::BeginTable("ws_kpi", 4,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_SizingStretchSame)) {
        const char* heads[4] = {"NET", "REALIZED", "OPEN", "SIGNALS"};
        for (int n = 0; n < 4; ++n)
            ImGui::TableSetupColumn(heads[n],
                                    ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(
                               pnl_color(e.net_lots)),
                           "%s", fmt_lots(e.net_lots).c_str());
        ImGui::TableNextColumn();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(
                               pnl_color(e.realized_cents)),
                           "%s", fmt_money_cents(e.realized_cents).c_str());
        ImGui::TableNextColumn();
        ImGui::Text("%d", e.open_positions);
        ImGui::TableNextColumn();
        ImGui::Text("%llu", static_cast<unsigned long long>(e.signals));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("orders %llu",
                            static_cast<unsigned long long>(e.orders));
        ImGui::TableNextColumn();
        ImGui::TextDisabled("fills %llu",
                            static_cast<unsigned long long>(e.fills));
        ImGui::TableNextColumn();
        ImGui::TextDisabled("closes %llu",
                            static_cast<unsigned long long>(e.closes));
        ImGui::TableNextColumn();
        ImGui::TextDisabled("gap %+.2f",
                            static_cast<double>(e.gap_x100) / 100.0);
        ImGui::EndTable();
    }
    ImGui::Spacing();
    ImGui::TextDisabled("order spacing remaining %d ms", e.spacing_remain_ms);

    ImGui::Spacing();
    section_label("DATAFEED ANALYSE - PER PROVIDER");
    if (ImGui::BeginTable("ws_cmp", 3,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("metric", ImGuiTableColumnFlags_WidthFixed,
                                150.0f);
        ImGui::TableSetupColumn("fast / leg a",
                                ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("slow / leg b",
                                ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        const auto rowv = [&](const char* label, const std::string& fast,
                              const std::string& slow, ImU32 fcol,
                              ImU32 scol) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", label);
            ImGui::TableNextColumn();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(fcol), "%s",
                               fast.c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(scol), "%s",
                               slow.c_str());
        };
        const std::string yes_no_fast =
            e.fast.connected ? "LOGON" : "DOWN";
        const std::string yes_no_slow =
            e.slow.connected ? "LOGON" : "DOWN";
        rowv("source", e.fast.source, e.slow.source, fast_col, slow_col);
        rowv("logon", yes_no_fast, yes_no_slow,
             e.fast.connected ? kColPositive : kColNegative,
             e.slow.connected ? kColPositive : kColNegative);
        rowv("subscribed", e.fast.subscribed ? "SUBSCRIBED" : "NOT SUB",
             e.slow.subscribed ? "SUBSCRIBED" : "NOT SUB",
             e.fast.subscribed ? kColPositive : kColWarnFg,
             e.slow.subscribed ? kColPositive : kColWarnFg);
        rowv("bid", fmt_px(e.fast.bid_px, e.fast.price_digits),
             fmt_px(e.slow.bid_px, e.slow.price_digits), fast_col, slow_col);
        rowv("ask", fmt_px(e.fast.ask_px, e.fast.price_digits),
             fmt_px(e.slow.ask_px, e.slow.price_digits), fast_col, slow_col);

        char fspread[64];
        char sspread[64];
        char favg[32];
        char savg[32];
        if (fa.samples > 0)
            std::snprintf(favg, sizeof(favg), "%.1f", fa.spread_avg);
        else
            std::snprintf(favg, sizeof(favg), "%s", "-");
        if (sa.samples > 0)
            std::snprintf(savg, sizeof(savg), "%.1f", sa.spread_avg);
        else
            std::snprintf(savg, sizeof(savg), "%s", "-");
        std::snprintf(fspread, sizeof(fspread), "%d / %s pt",
                      e.fast.spread_pts, favg);
        std::snprintf(sspread, sizeof(sspread), "%d / %s pt",
                      e.slow.spread_pts, savg);
        rowv("spread now / avg", fspread, sspread, fast_col, slow_col);

        char fage[48];
        char sage[48];
        const std::int64_t fast_age = feed_age_ms(e.fast, now_ns);
        const std::int64_t slow_age = feed_age_ms(e.slow, now_ns);
        std::snprintf(fage, sizeof(fage), "%s",
                      fast_age < 0 ? "never"
                                   : fmt_age_ms(fast_age).c_str());
        std::snprintf(sage, sizeof(sage), "%s",
                      slow_age < 0 ? "never"
                                   : fmt_age_ms(slow_age).c_str());
        rowv("last tick age", fage, sage, fast_col, slow_col);

        char ftps[48];
        char stps[48];
        std::snprintf(ftps, sizeof(ftps), "%s / %s",
                      fast_age >= 0 && fast_age <= 1000
                          ? fmt_tps(e.fast.tps_x10).c_str()
                          : "-",
                      fmt_tps(fa.tps_max_x10).c_str());
        std::snprintf(stps, sizeof(stps), "%s / %s",
                      slow_age >= 0 && slow_age <= 1000
                          ? fmt_tps(e.slow.tps_x10).c_str()
                          : "-",
                      fmt_tps(sa.tps_max_x10).c_str());
        rowv("tps now / max", ftps, stps, fast_col, slow_col);

        const std::string lot_fast =
            e.kind == 2 ? fmt_lots(e.net_lots) : std::string("-");
        const std::string lot_slow =
            e.kind == 1 || e.kind == 2 || e.kind == 3
                ? fmt_lots(e.net_lots)
                : std::string("-");
        rowv("net lot (engine)", lot_fast, lot_slow, fast_col, slow_col);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Bridge v2 reports the engine net book; "
                              "per-provider gross lots are not published.");

        rowv("feed state", feed_state_text(fast_state),
             feed_state_text(slow_state), feed_state_color(fast_state),
             feed_state_color(slow_state));
        ImGui::EndTable();
    }
    ImGui::TextDisabled("avg window %d s  |  %u fast / %u slow samples  |  "
                        "tps max = UI-observed peak",
                        g_ws.span_sec, fa.samples, sa.samples);

    if (point_px > 0 && e.fast.bid_px > 0 && e.slow.bid_px > 0) {
        const double fast_mid =
            (static_cast<double>(e.fast.bid_px) + e.fast.ask_px) / 2.0;
        const double slow_mid =
            (static_cast<double>(e.slow.bid_px) + e.slow.ask_px) / 2.0;
        const double delta_pts =
            (slow_mid - fast_mid) / static_cast<double>(point_px);
        const ImU32 dc = std::fabs(delta_pts) < 0.005
                            ? kColMutedFg
                            : (delta_pts > 0 ? kColWarnFg : kColInfo);
        ImGui::TextDisabled("Slow - fast mid:");
        ImGui::SameLine();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(dc), "%+.2f pt",
                           delta_pts);
        ImGui::SameLine();
        ImGui::TextDisabled("(fast is the entry reference)");
    }

    ImGui::Spacing();
    const bool exec_bad = e.exec_blocked != 0;
    const bool slip_bad = e.slip_blocked != 0;
    ImGui::TextColored(
        ImGui::ColorConvertU32ToFloat4(exec_bad ? kColNegative : kColPositive),
        "Execution Control  %s",
        exec_bad ? "PAUSED - RESTART REQUIRED" : "SAFE");
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextColored(
        ImGui::ColorConvertU32ToFloat4(slip_bad ? kColNegative : kColPositive),
        "Slippage Control  %s",
        slip_bad ? "PAUSED - RESTART REQUIRED" : "SAFE");
    ImGui::TextDisabled("exec above %d  |  slip above %d", e.exec_total,
                        e.slip_total);

    ImGui::Spacing();
    if (ImGui::Button("Open in Processors", ImVec2(170, 26)))
        open_processors = true;
    ImGui::SameLine();
    ImGui::TextDisabled("START/STOP, pause and flatten stay in one place");

    ImGui::Spacing();
    section_label("RECENT ENGINE EVENTS");
    int shown = 0;
    for (int n = static_cast<int>(g_audit_tail_len) - 1; n >= 0 && shown < 7;
         --n) {
        const auto& ev = g_audit_tail[n];
        if (std::strcmp(ev.engine, e.name) != 0) continue;
        char ts[24];
        format_utc_short(ev.ts_ns, ts, sizeof(ts));
        ImGui::TextDisabled("%s", ts);
        ImGui::SameLine(96.0f);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(
                               audit_kind_color(ev.kind)),
                           "%-6s", audit_kind_name(ev.kind));
        ImGui::SameLine();
        ImGui::TextUnformatted(ev.text);
        ++shown;
    }
    if (shown == 0)
        ImGui::TextDisabled("no events in the UI audit ring yet");
    return open_processors;
}

std::size_t ws_first_visible(const WsHistory& h, int span_sec) {
    if (h.count < 2) return 0;
    const WsPoint& last = h.at(h.count - 1);
    const std::uint64_t span_ns =
        static_cast<std::uint64_t>(span_sec > 0 ? span_sec : 60) *
        1000000000ULL;
    const std::uint64_t start =
        last.ts_ns > span_ns ? last.ts_ns - span_ns : 0;
    for (std::size_t k = 0; k < h.count; ++k)
        if (h.at(k).ts_ns >= start) return k;
    return h.count - 1;
}

// Entry/exit markers come from the UI audit tail, not from a new engine
// layout. Only lifecycle kinds are drawn; fills do not add a separate line.
void ws_draw_markers(ImDrawList* dl, const WsHistory& h,
                     const hft::UiEngineMeta& e, std::size_t first,
                     float lx, float rx, float ty, float by) {
    if (dl == nullptr || h.count < 2 || first >= h.count) return;
    const std::uint64_t t0 = h.at(first).ts_ns;
    const std::uint64_t t1 = h.at(h.count - 1).ts_ns;
    if (t1 <= t0 || rx <= lx) return;

    const auto xof = [&](std::uint64_t ts) {
        const double u =
            static_cast<double>(ts - t0) / static_cast<double>(t1 - t0);
        return lx + static_cast<float>(u) * (rx - lx);
    };
    float last_label_x = -100000.0f;
    int labels = 0;
    for (int n = static_cast<int>(g_audit_tail_len) - 1;
         n >= 0 && labels < 12; --n) {
        const auto& ev = g_audit_tail[n];
        if (std::strcmp(ev.engine, e.name) != 0) continue;
        if (ev.ts_ns < t0 || ev.ts_ns > t1) continue;
        ImU32 col = kColMutedFg;
        const char* tag = nullptr;
        switch (ev.kind) {
            case hft::UiAudit_Open: col = kColInfo; tag = "E"; break;
            case hft::UiAudit_Pair: col = kColInfo; tag = "P"; break;
            case hft::UiAudit_Close: col = kColWarnFg; tag = "X"; break;
            case hft::UiAudit_Revert: col = kColNegative; tag = "R"; break;
            default: break;
        }
        if (tag == nullptr) continue;
        const float x = xof(ev.ts_ns);
        if (x < lx || x > rx) continue;
        const ImU32 line_col = (col & 0x00FFFFFFu) | (120u << 24);
        dl->AddLine(ImVec2(x, ty), ImVec2(x, by), line_col, 1.0f);
        dl->AddTriangleFilled(ImVec2(x, by),
                              ImVec2(x - 4.0f, by - 6.0f),
                              ImVec2(x + 4.0f, by - 6.0f), col);
        if (x - last_label_x > 16.0f) {
            dl->AddText(ImVec2(x + 2.0f, ty + 2.0f), col, tag);
            last_label_x = x;
        }
        ++labels;
    }
}

void ws_price_chart(const WsHistory& h, const hft::UiEngineMeta& e,
                    int span_sec, float width, float height, bool hold) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImU32 grid = IM_COL32(0x33, 0x41, 0x55, 90);
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), kColCard);
    dl->AddRect(p, ImVec2(p.x + width, p.y + height), kColBorder);

    if (h.count < 2 || width < 80.0f || height < 60.0f) {
        dl->AddText(ImVec2(p.x + 12, p.y + 10), kColMutedFg,
                    "collecting price samples - 10 Hz");
        ImGui::Dummy(ImVec2(width, height));
        return;
    }

    const std::size_t first = ws_first_visible(h, span_sec);
    const std::size_t n = h.count - first;
    if (n < 2) {
        dl->AddText(ImVec2(p.x + 12, p.y + 10), kColMutedFg,
                    "collecting price samples - 10 Hz");
        ImGui::Dummy(ImVec2(width, height));
        return;
    }
    double lo = 1e18;
    double hi = -1e18;
    bool any = false;
    const auto consider = [&](std::int64_t px) {
        if (px <= 0) return;
        const double d = static_cast<double>(px) / 1e8;
        lo = d < lo ? d : lo;
        hi = d > hi ? d : hi;
        any = true;
    };
    for (std::size_t k = first; k < h.count; ++k) {
        const WsPoint& v = h.at(k);
        consider(v.fast_px);
        consider(v.fast_ask_px);
        consider(v.slow_px);
        consider(v.slow_ask_px);
    }
    if (!any || hi <= lo) {
        dl->AddText(ImVec2(p.x + 12, p.y + 10), kColMutedFg,
                    "no priced samples yet");
        ImGui::Dummy(ImVec2(width, height));
        return;
    }
    const double mid = (lo + hi) / 2.0;
    double pad = (hi - lo) * 0.14;
    if (pad <= 0.0) pad = mid * 0.0001;
    lo -= pad;
    hi += pad;
    const double t0 = static_cast<double>(h.at(first).ts_ns);
    const double t1 = static_cast<double>(h.at(h.count - 1).ts_ns);
    const float lx = p.x + 8.0f;
    const float rx = p.x + width - 72.0f;
    const float ty = p.y + 26.0f;
    const float by = p.y + height - 18.0f;
    const auto yof = [&](double v) {
        const double u = (v - lo) / (hi - lo);
        return by - static_cast<float>(u) * (by - ty);
    };
    const auto xof = [&](std::uint64_t ts) {
        const double u = t1 > t0
                             ? (static_cast<double>(ts) - t0) / (t1 - t0)
                             : 1.0;
        return lx + static_cast<float>(u) * (rx - lx);
    };
    for (int g = 0; g < 4; ++g) {
        const float gy = ty + (by - ty) * static_cast<float>(g) / 3.0f;
        dl->AddLine(ImVec2(lx, gy), ImVec2(rx, gy), grid);
    }
    for (int g = 0; g < 5; ++g) {
        const float gx = lx + (rx - lx) * static_cast<float>(g) / 4.0f;
        dl->AddLine(ImVec2(gx, ty), ImVec2(gx, by), grid);
    }

    // Four series: each provider's bid and ask. Bid is solid, ask is lighter
    // and dashed-in-feel (thinner). Colors: provider A = blue, provider B =
    // amber; ask reuses the same hue at a dimmer alpha so a mid is readable.
    const auto series = [&](std::int64_t WsPoint::*field, ImU32 col,
                            float thick) {
        bool have = false;
        ImVec2 prev{};
        for (std::size_t k = first; k < h.count; ++k) {
            const WsPoint& v = h.at(k);
            const std::int64_t px = v.*field;
            if (px <= 0) {
                have = false;
                continue;
            }
            const ImVec2 cur(xof(v.ts_ns),
                             yof(static_cast<double>(px) / 1e8));
            if (have) dl->AddLine(prev, cur, col, thick);
            prev = cur;
            have = true;
        }
    };
    const ImU32 a_bid = kColInfo;
    const ImU32 a_ask = IM_COL32(0x5A, 0xA0, 0xE0, 0xFF); // lighter blue
    const ImU32 b_bid = kColWarnFg;
    const ImU32 b_ask = IM_COL32(0xE0, 0xB0, 0x70, 0xFF); // lighter amber
    series(&WsPoint::fast_ask_px, a_ask, 1.0f);
    series(&WsPoint::slow_ask_px, b_ask, 1.0f);
    series(&WsPoint::fast_px, a_bid, 1.8f);
    series(&WsPoint::slow_px, b_bid, 1.8f);
    ws_draw_markers(dl, h, e, first, lx, rx, ty, by);

    // Axis labels use the actual price digits per provider (not a fixed 5dp).
    const int digits =
        e.fast.price_digits > 0
            ? e.fast.price_digits
            : (e.slow.price_digits > 0 ? e.slow.price_digits : 5);
    char top[64];
    char bot[64];
    char midbuf[64];
    std::snprintf(top, sizeof(top), "%.*f", digits, hi);
    std::snprintf(bot, sizeof(bot), "%.*f", digits, lo);
    std::snprintf(midbuf, sizeof(midbuf), "%.*f", digits, (lo + hi) * 0.5);
    dl->AddText(ImVec2(rx + 8, ty - 6), kColMutedFg, top);
    dl->AddText(ImVec2(rx + 8, (ty + by) * 0.5f - 6), kColMutedFg, midbuf);
    dl->AddText(ImVec2(rx + 8, by - 6), kColMutedFg, bot);
    const char* edge = hold ? "held" : "now";
    dl->AddText(ImVec2(rx - ImGui::CalcTextSize(edge).x, by + 2),
                kColMutedFg, edge);

    // Provider names: OneLeg = cFIX fast vs MT4/5 slow; TwoLeg = broker A/B.
    const bool two = e.kind == 2;
    const char* pa = two ? "BROKER A (MT4/5)"
                         : "FAST (cFIX)";
    const char* pb = two ? "BROKER B (MT4/5)"
                         : "SLOW (MT4/5)";
    const int da = e.fast.price_digits;
    const int db = e.slow.price_digits;
    char leg[256];
    std::snprintf(leg, sizeof(leg),
                  "%s bid %s ask %s   |   %s bid %s ask %s", pa,
                  fmt_px(e.fast.bid_px, da).c_str(),
                  fmt_px(e.fast.ask_px, da).c_str(), pb,
                  fmt_px(e.slow.bid_px, db).c_str(),
                  fmt_px(e.slow.ask_px, db).c_str());
    dl->AddText(ImVec2(p.x + 10, p.y + 6), kColForeground, leg);
    ImGui::Dummy(ImVec2(width, height));
}

void ws_gap_chart(const WsHistory& h, const hft::UiEngineMeta& e,
                  double min_level_open, double min_level_close,
                  int span_sec, float width, float height,
                  bool hold) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImU32 grid = IM_COL32(0x33, 0x41, 0x55, 90);
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), kColCard);
    dl->AddRect(p, ImVec2(p.x + width, p.y + height), kColBorder);

    if (h.count < 2 || width < 80.0f || height < 60.0f) {
        dl->AddText(ImVec2(p.x + 12, p.y + 10), kColMutedFg,
                    "collecting gap samples - 10 Hz");
        ImGui::Dummy(ImVec2(width, height));
        return;
    }
    const std::size_t first = ws_first_visible(h, span_sec);
    const std::size_t n = h.count - first;
    if (n < 2) {
        dl->AddText(ImVec2(p.x + 12, p.y + 10), kColMutedFg,
                    "collecting gap samples - 10 Hz");
        ImGui::Dummy(ImVec2(width, height));
        return;
    }
    double mx = 0.0;
    for (std::size_t k = first; k < h.count; ++k) {
        const double g = h.at(k).gap_x100 / 100.0;
        const double a = std::fabs(g);
        mx = a > mx ? a : mx;
    }
    const double open_level = std::fabs(min_level_open);
    const double close_level = std::fabs(min_level_close);
    if (open_level > mx) mx = open_level;
    if (close_level > mx) mx = close_level;
    if (mx < 0.01) mx = 0.01;
    mx *= 1.15;
    const double t0 = static_cast<double>(h.at(first).ts_ns);
    const double t1 = static_cast<double>(h.at(h.count - 1).ts_ns);
    const float lx = p.x + 8.0f;
    const float rx = p.x + width - 72.0f;
    const float ty = p.y + 26.0f;
    const float by = p.y + height - 18.0f;
    const float mid_y = (ty + by) / 2.0f;
    const auto xof = [&](std::uint64_t ts) {
        const double u = t1 > t0
                             ? (static_cast<double>(ts) - t0) / (t1 - t0)
                             : 1.0;
        return lx + static_cast<float>(u) * (rx - lx);
    };
    const auto yof = [&](double v) {
        const double u = v / mx; // -1..+1
        return mid_y - static_cast<float>(u) * ((by - ty) / 2.0f);
    };
    for (int g = 0; g < 4; ++g) {
        const float gy = ty + (by - ty) * static_cast<float>(g) / 3.0f;
        dl->AddLine(ImVec2(lx, gy), ImVec2(rx, gy), grid);
    }
    dl->AddLine(ImVec2(lx, mid_y), ImVec2(rx, mid_y), kColBorder, 1.0f);

    const auto dashed_level = [&](double value, ImU32 col, const char* label) {
        if (value <= 0.0 || value > mx * 1.0001) return;
        const float y = yof(value);
        for (float x = lx; x + 5.0f < rx; x += 9.0f)
            dl->AddLine(ImVec2(x, y), ImVec2(x + 5.0f, y), col,
                        1.25f);
        dl->AddText(ImVec2(lx + 4.0f, (std::max)(ty, y - 16.0f)), col, label);
    };
    dashed_level(open_level, kColInfo, "MIN OPEN +");
    dashed_level(close_level, kColWarnFg, "CLOSE TARGET +");
    if (open_level > 0.0)
        dashed_level(-open_level, IM_COL32(0x38, 0xBD, 0xF8, 110),
                     "MIN OPEN -");
    dl->AddText(ImVec2(rx + 8.0f, mid_y - 14.0f), kColMutedFg,
                "BUY +");
    dl->AddText(ImVec2(rx + 8.0f, mid_y + 2.0f), kColMutedFg,
                "SELL -");

    bool have = false;
    ImVec2 prev{};
    for (std::size_t k = first; k < h.count; ++k) {
        const WsPoint& v = h.at(k);
        const ImVec2 cur(xof(v.ts_ns), yof(v.gap_x100 / 100.0));
        if (have) dl->AddLine(prev, cur, kColWarnFg, 1.6f);
        prev = cur;
        have = true;
    }
    ws_draw_markers(dl, h, e, first, lx, rx, ty, by);
    char top[32];
    char bot[32];
    std::snprintf(top, sizeof(top), "%+.2f", mx);
    std::snprintf(bot, sizeof(bot), "%+.2f", -mx);
    dl->AddText(ImVec2(rx + 8, ty - 6), kColMutedFg, top);
    dl->AddText(ImVec2(rx + 8, by - 6), kColMutedFg, bot);
    const char* edge = hold ? "held" : "now";
    dl->AddText(ImVec2(rx - ImGui::CalcTextSize(edge).x, by + 2),
                kColMutedFg, edge);

    const double gap = h.at(h.count - 1).gap_x100 / 100.0;
    char leg[64];
    std::snprintf(leg, sizeof(leg), "GAP %+.2f pt", gap);
    dl->AddText(ImVec2(p.x + 10, p.y + 6), kColForeground, leg);
    ImGui::Dummy(ImVec2(width, height));
}

struct WsTradeStat {
    double        p50 = 0.0;
    double        p95 = 0.0;
    double        avg = 0.0;
    std::uint32_t n = 0;
};

template <std::size_t N>
WsTradeStat ws_trade_stat(std::array<double, N>& values, std::uint32_t n) {
    WsTradeStat out{};
    out.n = n;
    if (n == 0) return out;
    double sum = 0.0;
    for (std::uint32_t i = 0; i < n; ++i) sum += values[i];
    out.avg = sum / static_cast<double>(n);
    std::sort(values.begin(), values.begin() + n);
    const auto pick = [&](double pct) {
        const double rank = std::ceil(pct * static_cast<double>(n));
        std::size_t idx = rank > 0.0
                              ? static_cast<std::size_t>(rank) - 1
                              : 0;
        if (idx >= static_cast<std::size_t>(n))
            idx = static_cast<std::size_t>(n) - 1;
        return values[idx];
    };
    out.p50 = pick(0.50);
    out.p95 = pick(0.95);
    return out;
}

std::string ws_save_orders_csv(const hft::UiTradesBlob& blob,
                              const char* engine) {
    if (blob.count == 0)
        return "CSV not saved: no confirmed trades yet";
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                  st.wSecond);
    const std::string path =
        ui_state_dir() + "\\orders_" + ws_safe_tag(engine) + "_" +
        stamp + ".csv";
    std::ofstream out(path, std::ios::trunc);
    if (!out) return "CSV not saved: cannot open " + path;
    out << "close_utc,open_utc,engine,symbol,side,lots,entry_px,exit_px,"
           "requested_px,pnl_points,pnl_currency,entry_slip_pts,"
           "exit_slip_pts,execution_ms,execution2_ms,hold_ms,gap_pts,"
           "reason\n";
    std::uint32_t written = 0;
    for (int i = static_cast<int>(blob.count) - 1; i >= 0; --i) {
        const hft::UiTradeRow& r = blob.rows[i];
        if (std::strcmp(r.engine, engine) != 0) continue;
        const char* side = r.side == 0 ? "BUY" : "SELL";
        if (g_ws.filter[0] != '\0' &&
            !contains_ci(r.symbol, g_ws.filter) &&
            !contains_ci(r.reason, g_ws.filter) &&
            !contains_ci(side, g_ws.filter))
            continue;
        char close_utc[40];
        char open_utc[40];
        format_utc(r.close_ns, close_utc, sizeof(close_utc));
        if (r.open_ns > 0)
            format_utc(r.open_ns, open_utc, sizeof(open_utc));
        else
            std::snprintf(open_utc, sizeof(open_utc), "-");
        char buf[512];
        std::snprintf(
            buf, sizeof(buf),
            "%s,%s,\"%s\",\"%s\",%s,%s,%s,%s,%s,%.2f,%.2f,%.2f,%.2f,"
            "%.3f,%.3f,%.3f,%.2f,\"%s\"\n",
            close_utc, open_utc, r.engine, r.symbol, side,
            hft::lots_to_string(static_cast<hft::Lots>(r.lots)).c_str(),
            hft::px_to_string(static_cast<hft::Px>(r.entry_px)).c_str(),
            hft::px_to_string(static_cast<hft::Px>(r.exit_px)).c_str(),
            hft::px_to_string(static_cast<hft::Px>(r.requested_px)).c_str(),
            r.pnl_points, r.pnl_currency, r.entry_slip_pts,
            r.exit_slip_pts, r.exec_entry_ms, r.exec_exit_ms,
            r.hold_ms, r.gap_pts, r.reason);
        out << buf;
        ++written;
    }
    if (!out) return "CSV not saved: write failed " + path;
    return "saved " + std::to_string(written) + " trades -> " + path;
}

void draw_ws_orders_audit(const hft::UiEngineMeta& e) {
    ImGui::TextDisabled("Audit-derived order lifecycle for %s", e.name);
    ImGui::SameLine();
    ImGui::TextDisabled("- broker ticket ids are in the text");
    ImGui::SetNextItemWidth(240.0f);
    ImGui::InputTextWithHint("##ws_order_filter", "filter text", g_ws.filter,
                            IM_ARRAYSIZE(g_ws.filter));
    ImGui::SameLine();
    if (ImGui::Button("Clear", ImVec2(70, 24))) g_ws.filter[0] = '\0';

    if (ImGui::BeginTable("ws_orders", 4,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("utc", ImGuiTableColumnFlags_WidthFixed, 96.0f);
        ImGui::TableSetupColumn("kind", ImGuiTableColumnFlags_WidthFixed,
                                72.0f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthFixed,
                                60.0f);
        ImGui::TableSetupColumn("text", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        int shown = 0;
        for (int n = static_cast<int>(g_audit_tail_len) - 1;
             n >= 0 && shown < 250; --n) {
            const auto& ev = g_audit_tail[n];
            if (ev.kind == hft::UiAudit_System) continue;
            if (std::strcmp(ev.engine, e.name) != 0) continue;
            if (!contains_ci(ev.text, g_ws.filter)) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char ts[16];
            format_utc_short(ev.ts_ns, ts, sizeof(ts));
            ImGui::TextDisabled("%s", ts);
            ImGui::TableNextColumn();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(
                                   audit_kind_color(ev.kind)),
                               "%s", audit_kind_name(ev.kind));
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%u", ev.value);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(ev.text);
            ++shown;
        }
        if (shown == 0) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("No lifecycle events for this processor.");
        }
        ImGui::EndTable();
    }
}

void draw_ws_orders(const hft::UiEngineMeta& e,
                    const hft::UiTradesBlob& blob, bool journal_ok) {
    if (!journal_ok) {
        ImGui::TextColored(
            ImGui::ColorConvertU32ToFloat4(kColWarnFg),
            "Trade journal v1 is absent - relaunch hft_mvp with this build "
            "for fill prices, slippage and execution percentiles.");
        ImGui::Spacing();
        draw_ws_orders_audit(e);
        return;
    }

    std::array<double, hft::kUiTradesRing> exec_in{};
    std::array<double, hft::kUiTradesRing> exec_out{};
    std::array<double, hft::kUiTradesRing> hold{};
    std::uint32_t n_in = 0;
    std::uint32_t n_out = 0;
    std::uint32_t n_hold = 0;
    std::uint32_t shown = 0;
    std::uint32_t wins = 0;

    for (int i = static_cast<int>(blob.count) - 1; i >= 0; --i) {
        const hft::UiTradeRow& r = blob.rows[i];
        if (std::strcmp(r.engine, e.name) != 0) continue;
        const char* side = r.side == 0 ? "BUY" : "SELL";
        if (g_ws.filter[0] != '\0' &&
            !contains_ci(r.symbol, g_ws.filter) &&
            !contains_ci(r.reason, g_ws.filter) &&
            !contains_ci(side, g_ws.filter))
            continue;
        ++shown;
        if (r.pnl_currency > 0.0) ++wins;
        if (r.exec_entry_ms > 0.0 && n_in < hft::kUiTradesRing)
            exec_in[n_in++] = r.exec_entry_ms;
        if (r.exec_exit_ms > 0.0 && n_out < hft::kUiTradesRing)
            exec_out[n_out++] = r.exec_exit_ms;
        if (r.hold_ms > 0.0 && n_hold < hft::kUiTradesRing)
            hold[n_hold++] = r.hold_ms;
    }

    const WsTradeStat si = ws_trade_stat(exec_in, n_in);
    const WsTradeStat so = ws_trade_stat(exec_out, n_out);
    const WsTradeStat sh = ws_trade_stat(hold, n_hold);

    ImGui::SetNextItemWidth(220.0f);
    ImGui::InputTextWithHint("##ws_order_filter", "filter side / reason",
                            g_ws.filter, IM_ARRAYSIZE(g_ws.filter));
    ImGui::SameLine();
    if (ImGui::Button("Clear", ImVec2(70, 24))) g_ws.filter[0] = '\0';
    ImGui::SameLine(0.0f, 18.0f);
    if (ImGui::Button("EXPORT CSV", ImVec2(110, 24)))
        g_ws_orders_status = ws_save_orders_csv(blob, e.name);
    if (!g_ws_orders_status.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", g_ws_orders_status.c_str());
    }

    char summary[320];
    std::snprintf(
        summary, sizeof(summary),
        "%u confirmed closes   WIN %.1f%%   EXEC P50/P95 %.1f / %.1f ms"
        "   EXEC2 P50/P95 %.1f / %.1f ms   HOLD P50/P95 %s / %s",
        shown,
        shown > 0 ? 100.0 * static_cast<double>(wins) /
                        static_cast<double>(shown)
                  : 0.0,
        si.p50, si.p95, so.p50, so.p95,
        fmt_age_ms(static_cast<std::int64_t>(sh.p50)).c_str(),
        fmt_age_ms(static_cast<std::int64_t>(sh.p95)).c_str());
    ImGui::TextDisabled("%s", summary);

    if (ImGui::BeginTable("ws_trades", 12,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_ScrollX |
                              ImGuiTableFlags_Resizable |
                              ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("close utc",
                                ImGuiTableColumnFlags_WidthFixed, 96.0f);
        ImGui::TableSetupColumn("side", ImGuiTableColumnFlags_WidthFixed,
                                46.0f);
        ImGui::TableSetupColumn("lots", ImGuiTableColumnFlags_WidthFixed,
                                62.0f);
        ImGui::TableSetupColumn("entry", ImGuiTableColumnFlags_WidthFixed,
                                84.0f);
        ImGui::TableSetupColumn("exit", ImGuiTableColumnFlags_WidthFixed,
                                84.0f);
        ImGui::TableSetupColumn("slip e/x", ImGuiTableColumnFlags_WidthFixed,
                                86.0f);
        ImGui::TableSetupColumn("exec / exec2",
                                ImGuiTableColumnFlags_WidthFixed, 96.0f);
        ImGui::TableSetupColumn("hold", ImGuiTableColumnFlags_WidthFixed,
                                68.0f);
        ImGui::TableSetupColumn("pnl pt",
                                ImGuiTableColumnFlags_WidthFixed, 76.0f);
        ImGui::TableSetupColumn("pnl $",
                                ImGuiTableColumnFlags_WidthFixed, 82.0f);
        ImGui::TableSetupColumn("gap", ImGuiTableColumnFlags_WidthFixed,
                                62.0f);
        ImGui::TableSetupColumn("reason",
                                ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        const auto pcol = [](double v) {
            return v > 0.0049 ? kColPositive
                              : (v < -0.0049 ? kColNegative : kColMutedFg);
        };
        const int digits =
            e.slow.price_digits > 0
                ? e.slow.price_digits
                : (e.fast.price_digits > 0 ? e.fast.price_digits : 5);
        if (shown == 0) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("No confirmed closes yet - the journal "
                                "appears on the first broker FILLED exit.");
        }
        for (int i = static_cast<int>(blob.count) - 1;
             i >= 0; --i) {
            const hft::UiTradeRow& r = blob.rows[i];
            if (std::strcmp(r.engine, e.name) != 0) continue;
            const char* side = r.side == 0 ? "BUY" : "SELL";
            if (g_ws.filter[0] != '\0' &&
                !contains_ci(r.symbol, g_ws.filter) &&
                !contains_ci(r.reason, g_ws.filter) &&
                !contains_ci(side, g_ws.filter))
                continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char ts[16];
            format_utc_short(r.close_ns, ts, sizeof(ts));
            ImGui::TextDisabled("%s", ts);
            if (ImGui::IsItemHovered()) {
                char full[64];
                format_utc(r.close_ns, full, sizeof(full));
                ImGui::SetTooltip("%s", full);
            }
            ImGui::TableNextColumn();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(
                    r.side == 0 ? kColInfo : kColWarnFg),
                "%s", side);
            if (g_font_mono != nullptr) ImGui::PushFont(g_font_mono);
            ImGui::TableNextColumn();
            right_text("%s",
                       hft::lots_to_string(
                           static_cast<hft::Lots>(r.lots)).c_str());
            ImGui::TableNextColumn();
            right_text("%s",
                       fmt_px(r.entry_px, digits).c_str());
            ImGui::TableNextColumn();
            right_text("%s",
                       fmt_px(r.exit_px, digits).c_str());
            ImGui::TableNextColumn();
            right_text("%.1f / %.1f", r.entry_slip_pts,
                       r.exit_slip_pts);
            ImGui::TableNextColumn();
            right_text("%.1f / %.1f", r.exec_entry_ms,
                       r.exec_exit_ms);
            ImGui::TableNextColumn();
            right_text("%s",
                       fmt_age_ms(static_cast<std::int64_t>(
                                      r.hold_ms))
                           .c_str());
            if (g_font_mono != nullptr) ImGui::PopFont();
            ImGui::TableNextColumn();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(pcol(
                    r.pnl_points)),
                "%+.2f", r.pnl_points);
            ImGui::TableNextColumn();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(pcol(
                    r.pnl_currency)),
                "%+.2f", r.pnl_currency);
            if (g_font_mono != nullptr) ImGui::PushFont(g_font_mono);
            ImGui::TableNextColumn();
            right_text("%+.2f", r.gap_pts);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.reason[0] ? r.reason : "-");
            if (g_font_mono != nullptr) ImGui::PopFont();
        }
        ImGui::EndTable();
    }
}

struct WsDeltaStat {
    std::uint32_t n = 0;
    std::uint32_t fast_lead = 0;
    std::uint32_t slow_lead = 0;
    std::uint32_t tie = 0;
    double        avg_us = 0.0;
    double        p50_abs_us = 0.0;
    double        p95_abs_us = 0.0;
    double        max_abs_us = 0.0;
    std::int64_t  last_ns = 0;
};

WsDeltaStat ws_delta_stat(const WsHistory& h, int span_sec) {
    WsDeltaStat out{};
    if (h.fd_count == 0) return out;
    const std::uint64_t span_ns =
        static_cast<std::uint64_t>(span_sec > 0 ? span_sec : 60) *
        1000000000ULL;
    const std::uint64_t last_ts = h.delta_at(h.fd_count - 1).ts_ns;
    const std::uint64_t cutoff = last_ts > span_ns ? last_ts - span_ns : 0;
    std::array<double, kWsFeedDeltas> abs_us{};
    double sum = 0.0;
    for (std::size_t k = 0; k < h.fd_count; ++k) {
        const WsFeedDelta& d = h.delta_at(k);
        if (d.ts_ns < cutoff) continue;
        const double us = static_cast<double>(d.delta_ns) / 1000.0;
        abs_us[out.n] = std::fabs(us);
        sum += us;
        if (d.delta_ns < 0) ++out.fast_lead;
        else if (d.delta_ns > 0) ++out.slow_lead;
        else ++out.tie;
        ++out.n;
    }
    if (out.n == 0) return out;
    out.avg_us = sum / static_cast<double>(out.n);
    out.last_ns = h.delta_at(h.fd_count - 1).delta_ns;
    std::sort(abs_us.begin(), abs_us.begin() + out.n);
    const auto pick = [&](double pct) {
        const double rank = std::ceil(pct * static_cast<double>(out.n));
        std::size_t idx = rank > 0.0
                              ? static_cast<std::size_t>(rank) - 1
                              : 0;
        if (idx >= static_cast<std::size_t>(out.n))
            idx = static_cast<std::size_t>(out.n) - 1;
        return abs_us[idx];
    };
    out.p50_abs_us = pick(0.50);
    out.p95_abs_us = pick(0.95);
    out.max_abs_us = abs_us[out.n - 1];
    return out;
}

void draw_ws_feed_compare(const hft::UiEngineMeta& e, const WsHistory& h,
                          std::uint64_t ui_now) {
    (void)ui_now;
    const WsDeltaStat st = ws_delta_stat(h, g_ws.span_sec);
    ImGui::TextWrapped(
        "PROVIDER A = fast feed (%s)   |   PROVIDER B = slow feed (%s)",
        e.fast.source[0] ? e.fast.source : "unknown",
        e.slow.source[0] ? e.slow.source : "unknown");
    ImGui::TextDisabled("Select another processor in the rail to compare "
                        "its provider pair. Positive delta = A arrived "
                        "later (B leads); negative = A leads.");
    ImGui::Spacing();

    ImGui::SetNextItemWidth(220);
    if (ImGui::Button("READ summary_feed.csv", ImVec2(210, 24))) {
        (void)read_trace_csv("summary_feed.csv", g_feed_rows,
                            g_feed_rows_status, 64);
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(560);
    ImGui::InputText("Trace dir", g_opts.trace_dir,
                     sizeof(g_opts.trace_dir));
    ImGui::SameLine();
    if (ImGui::Button("Clear", ImVec2(70, 24))) {
        g_feed_rows.clear();
        g_feed_rows_status.clear();
    }
    ImGui::SameLine();
    if (ImGui::Button("EXPORT SKEW CSV", ImVec2(150, 24))) {
        SYSTEMTIME sys{};
        GetSystemTime(&sys);
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                      sys.wYear, sys.wMonth, sys.wDay, sys.wHour,
                      sys.wMinute, sys.wSecond);
        const std::string path =
            ui_state_dir() + "\\feed_skew_" + ws_safe_tag(e.name) + "_" +
            stamp + ".csv";
        std::ofstream out(path, std::ios::trunc);
        if (!out) {
            g_feed_export_status = "CSV not saved: cannot open " + path;
        } else {
            out << "utc,ts_ns,fast_tick_ns,slow_tick_ns,delta_us\n";
            for (std::size_t k = 0; k < h.fd_count; ++k) {
                const WsFeedDelta& d = h.delta_at(k);
                char utc[40];
                format_utc(d.ts_ns, utc, sizeof(utc));
                out << utc << ',' << d.ts_ns << ',' << d.fast_tick_ns
                    << ',' << d.slow_tick_ns << ','
                    << static_cast<double>(d.delta_ns) / 1000.0 << '\n';
            }
            g_feed_export_status = out
                ? "saved " + std::to_string(h.fd_count) +
                      " skew rows -> " + path
                : "CSV write failed: " + path;
        }
    }
    if (!g_feed_export_status.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", g_feed_export_status.c_str());
    }
    if (!g_feed_rows_status.empty())
        ImGui::TextDisabled("%s", g_feed_rows_status.c_str());

    if (st.n == 0) {
        ImGui::Spacing();
        ImGui::TextDisabled(
            "No paired samples yet - waiting for both feeds to publish a "
            "tick stamp (%zu atomic observations).",
            h.fd_count);
        return;
    }

    if (ImGui::BeginTable("ws_feed_stats", 2,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("metric", ImGuiTableColumnFlags_WidthFixed,
                                230.0f);
        ImGui::TableSetupColumn("value",
                                 ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        const auto row = [&](const char* k, const char* v) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", k);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(v);
        };
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%u (window %d s)", st.n,
                      g_ws.span_sec);
        row("paired skew observations", buf);
        std::snprintf(buf, sizeof(buf), "%.2f ms", st.avg_us / 1000.0);
        row("mean signed delta (A - B)", buf);
        std::snprintf(buf, sizeof(buf), "%.2f / %.2f ms",
                      st.p50_abs_us / 1000.0, st.p95_abs_us / 1000.0);
        row("absolute lead p50 / p95", buf);
        std::snprintf(buf, sizeof(buf), "%.2f ms", st.max_abs_us / 1000.0);
        row("absolute lead max", buf);
        std::snprintf(buf, sizeof(buf), "%u (%.1f%%)", st.fast_lead,
                      st.n > 0 ? 100.0 * static_cast<double>(st.fast_lead) /
                                    static_cast<double>(st.n)
                              : 0.0);
        row("A ahead (A arrived first)", buf);
        std::snprintf(buf, sizeof(buf), "%u (%.1f%%)", st.slow_lead,
                      st.n > 0 ? 100.0 * static_cast<double>(st.slow_lead) /
                                    static_cast<double>(st.n)
                              : 0.0);
        row("B ahead (B arrived first)", buf);
        std::snprintf(buf, sizeof(buf), "%u (%.1f%%)", st.tie,
                      st.n > 0 ? 100.0 * static_cast<double>(st.tie) /
                                    static_cast<double>(st.n)
                              : 0.0);
        row("same receive nanosecond", buf);
        std::snprintf(buf, sizeof(buf), "%+.1f us", st.last_ns / 1000.0);
        row("latest A - B", buf);
        ImGui::EndTable();
    }
    ImGui::TextDisabled("Each point is the newest fast/slow tick stamp "
                        "when either changes; this is a receive skew "
                        "sample, not a matched update pair.");

    ImGui::Spacing();
    section_label("TIMELINE - SIGNED RECEIVE SKEW");
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = 170.0f;
    const float lx = p.x + 74.0f;
    const float rx = p.x + width - 12.0f;
    const float ty = p.y + 8.0f;
    const float by = p.y + height - 8.0f;
    if (rx > lx + 10.0f) {
        dl->AddRectFilled(ImVec2(p.x, p.y), ImVec2(p.x + width, p.y + height),
                          kColCard, 4.0f);
        dl->AddRect(ImVec2(p.x, p.y), ImVec2(p.x + width, p.y + height),
                    kColBorder, 4.0f);
        double range_us = 1000.0;
        std::size_t first = 0;
        for (; first + 1 < h.fd_count; ++first) {
            const std::uint64_t cutoff =
                static_cast<std::uint64_t>(g_ws.span_sec) * 1000000000ULL;
            if (h.delta_at(h.fd_count - 1).ts_ns -
                h.delta_at(first).ts_ns < cutoff)
                break;
        }
        for (std::size_t k = first; k < h.fd_count; ++k) {
            const double us =
                std::fabs(static_cast<double>(h.delta_at(k).delta_ns)) /
                1000.0;
            if (us > range_us) range_us = us;
        }
        range_us *= 1.1;
        const double t0 = static_cast<double>(h.delta_at(first).ts_ns);
        const double t1 = static_cast<double>(
            h.delta_at(h.fd_count - 1).ts_ns);
        const float mid_y = (ty + by) / 2.0f;
        if (t1 > t0)
            dl->AddLine(ImVec2(lx, mid_y), ImVec2(rx, mid_y),
                        kColBorder, 1.0f);
        ImVec2 prior{};
        bool have = false;
        for (std::size_t k = first; k < h.fd_count; ++k) {
            const WsFeedDelta& d = h.delta_at(k);
            const double us = static_cast<double>(d.delta_ns) / 1000.0;
            const float x = t1 > t0
                ? lx + static_cast<float>((static_cast<double>(d.ts_ns) -
                                           t0) / (t1 - t0)) * (rx - lx)
                : (lx + rx) / 2.0f;
            const float y = mid_y - static_cast<float>(
                us / range_us) * (mid_y - ty);
            if (have) dl->AddLine(prior, ImVec2(x, y), kColInfo, 1.2f);
            prior = ImVec2(x, y);
            have = true;
        }
        char top[32], bot[32], zero[32];
        std::snprintf(top, sizeof(top), "%+.0f ms", range_us / 1000.0);
        std::snprintf(bot, sizeof(bot), "%+.0f ms", -range_us / 1000.0);
        std::snprintf(zero, sizeof(zero), "0");
        dl->AddText(ImVec2(p.x + 4.0f, ty), kColMutedFg, top);
        dl->AddText(ImVec2(p.x + 4.0f, by - 14.0f), kColMutedFg, bot);
        dl->AddText(ImVec2(p.x + 4.0f, mid_y - 7.0f), kColMutedFg, zero);
        dl->AddText(ImVec2(lx, by + 4.0f), kColMutedFg,
                    "older -> newest");
    }
    ImGui::Dummy(ImVec2(width, height));

    ImGui::Spacing();
    section_label("HISTOGRAM - SIGNED SKEW BUCKETS");
    static const char* kBinLabel[13] = {
        "< -100 ms", "-100..-50", "-50..-20", "-20..-10", "-10..-5",
        "-5..-2", "-2..+2", "+2..5", "+5..10", "+10..20",
        "+20..50", "+50..100", "> +100 ms"};
    static const double kBinEdge[12] = {
        -100.0, -50.0, -20.0, -10.0, -5.0, -2.0,
        2.0, 5.0, 10.0, 20.0, 50.0, 100.0};
    std::uint32_t bins[13]{};
    const auto bin_of = [](double us) {
        for (int i = 0; i < 12; ++i)
            if (us < kBinEdge[i]) return i;
        return 12;
    };
    for (std::size_t k = 0; k < h.fd_count; ++k)
        ++bins[bin_of(static_cast<double>(h.delta_at(k).delta_ns) /
                      1000.0)];
    std::uint32_t max_bin = 1;
    for (const std::uint32_t v : bins)
        if (v > max_bin) max_bin = v;
    if (ImGui::BeginTable("ws_feed_hist", 4,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("bucket",
                                 ImGuiTableColumnFlags_WidthFixed, 130.0f);
        ImGui::TableSetupColumn("count",
                                 ImGuiTableColumnFlags_WidthFixed, 64.0f);
        ImGui::TableSetupColumn("share",
                                 ImGuiTableColumnFlags_WidthFixed, 72.0f);
        ImGui::TableSetupColumn("bar",
                                  ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (int i = 0; i < 13; ++i) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(kBinLabel[i]);
            ImGui::TableNextColumn();
            right_text("%u", bins[i]);
            ImGui::TableNextColumn();
            right_text("%.1f%%", h.fd_count > 0
                               ? 100.0 * static_cast<double>(bins[i]) /
                                     static_cast<double>(h.fd_count)
                               : 0.0);
            ImGui::TableNextColumn();
            ImGui::ProgressBar(
                static_cast<float>(bins[i]) /
                    static_cast<float>(max_bin),
                ImVec2(220, 12), "");
        }
        ImGui::EndTable();
    }

    if (g_feed_rows.size() > 1) {
        ImGui::Spacing();
        section_label("SESSION SUMMARY - summary_feed.csv");
        ImGui::TextDisabled("Matching provider labels are highlighted. "
                            "A positive avg means A arrived later (B led).");
        if (ImGui::BeginTable("ws_feed_summary", 7,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("provider a",
                                     ImGuiTableColumnFlags_WidthFixed,
                                     150.0f);
            ImGui::TableSetupColumn("provider b",
                                     ImGuiTableColumnFlags_WidthFixed,
                                     150.0f);
            ImGui::TableSetupColumn("samples",
                                     ImGuiTableColumnFlags_WidthFixed,
                                     80.0f);
            ImGui::TableSetupColumn("a lead",
                                     ImGuiTableColumnFlags_WidthFixed,
                                     80.0f);
            ImGui::TableSetupColumn("b lead",
                                     ImGuiTableColumnFlags_WidthFixed,
                                     80.0f);
            ImGui::TableSetupColumn("avg us",
                                     ImGuiTableColumnFlags_WidthFixed,
                                     96.0f);
            ImGui::TableSetupColumn("last us",
                                     ImGuiTableColumnFlags_WidthFixed,
                                     96.0f);
            ImGui::TableHeadersRow();
            const std::size_t limit =
                std::min<std::size_t>(g_feed_rows.size(), 33);
            for (std::size_t r = 1; r < limit; ++r) {
                const auto& cols = g_feed_rows[r];
                if (cols.size() < 2) continue;
                const bool match =
                    (std::strcmp(cols[0].c_str(), e.fast.source) == 0 &&
                     std::strcmp(cols[1].c_str(), e.slow.source) == 0) ||
                    (std::strcmp(cols[0].c_str(), e.slow.source) == 0 &&
                     std::strcmp(cols[1].c_str(), e.fast.source) == 0);
                ImGui::TableNextRow();
                if (match)
                    ImGui::TableSetBgColor(
                        ImGuiTableBgTarget_RowBg0,
                        IM_COL32(0x38, 0xBD, 0xF8, 40));
                for (int c = 0; c < 7; ++c) {
                    ImGui::TableNextColumn();
                    if (c < static_cast<int>(cols.size()))
                        ImGui::TextUnformatted(cols[c].c_str());
                    else
                        ImGui::TextDisabled("-");
                }
            }
            ImGui::EndTable();
        }
    }
}

void draw_ws_discovery(const hft::UiEngineMeta& e,
                       const hft::UiTradesBlob& blob, bool journal_ok) {
    struct DiscBucket {
        const char* label = "";
        double      lo_ms = 0.0;
        double      hi_ms = 0.0;
    };
    static const DiscBucket kDefs[9] = {
        {"< 100 ms", 0.0, 100.0},
        {"100..250 ms", 100.0, 250.0},
        {"250..500 ms", 250.0, 500.0},
        {"500..999 ms", 500.0, 1000.0},
        {"1..2 s", 1000.0, 2000.0},
        {"2..5 s", 2000.0, 5000.0},
        {"5..10 s", 5000.0, 10000.0},
        {"10..30 s", 10000.0, 30000.0},
        {">= 30 s", 30000.0, 1.0e300},
    };
    struct DiscAgg {
        std::uint32_t n = 0;
        std::uint32_t wins = 0;
        std::uint32_t zero_slip = 0;
        double        pnl_points = 0.0;
        double        pnl_currency = 0.0;
    };
    DiscAgg buckets[9]{};
    std::uint32_t n = 0;
    std::uint32_t wins = 0;
    std::uint32_t under_100 = 0;
    std::uint32_t under_1s = 0;
    std::uint32_t zero_slip = 0;
    std::uint32_t fast_loss = 0;
    double sum_points = 0.0;
    double sum_currency = 0.0;
    double sum_hold = 0.0;
    std::array<double, hft::kUiTradesRing> holds{};

    if (journal_ok) {
        for (std::uint32_t i = 0; i < blob.count; ++i) {
            const hft::UiTradeRow& r = blob.rows[i];
            if (std::strcmp(r.engine, e.name) != 0) continue;
            const double hold = r.hold_ms > 0.0 ? r.hold_ms : 0.0;
            if (n < hft::kUiTradesRing) holds[n] = hold;
            const bool win = r.pnl_currency > 0.0;
            const bool flat_slip =
                r.entry_slip_pts <= 0.005 && r.exit_slip_pts <= 0.005;
            ++n;
            if (win) ++wins;
            if (hold < 100.0) ++under_100;
            if (hold < 1000.0) ++under_1s;
            if (flat_slip) ++zero_slip;
            if (hold < 1000.0 && r.pnl_currency < 0.0) ++fast_loss;
            sum_points += r.pnl_points;
            sum_currency += r.pnl_currency;
            sum_hold += hold;
            int b = 0;
            for (int k = 0; k < 9; ++k) {
                if (hold >= kDefs[k].lo_ms && hold < kDefs[k].hi_ms) {
                    b = k;
                    break;
                }
            }
            ++buckets[b].n;
            buckets[b].pnl_points += r.pnl_points;
            buckets[b].pnl_currency += r.pnl_currency;
            if (win) ++buckets[b].wins;
            if (flat_slip) ++buckets[b].zero_slip;
        }
    }

    ImGui::TextWrapped("Trades Discovery - %s / %s (confirmed-close window)",
                       e.name, e.symbol);
    ImGui::TextDisabled("Win means realized account-currency P&L > 0. "
                        "Zero slip means entry and exit adverse slippage "
                        "both 0. Fast means hold < 1 s.");
    if (!journal_ok) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                           "Trade journal v1 is absent - relaunch hft_mvp "
                           "with this build to collect discovery data.");
    } else if (n == 0) {
        ImGui::TextDisabled("No confirmed closes yet for this processor.");
    }

    if (ImGui::BeginTable("ws_disc_sum", 2,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("metric", ImGuiTableColumnFlags_WidthFixed,
                                230.0f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        const auto row = [&](const char* k, const char* v) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", k);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(v);
        };
        char b0[128], b1[128], b2[128], b3[128], b4[128], b5[128];
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("confirmed closes");
        ImGui::TableNextColumn();
        right_text("%u", n);
        std::snprintf(b0, sizeof b0, "%.1f%% (%u)",
                      n ? 100.0 * under_100 / n : 0.0, under_100);
        row("hold < 100 ms", b0);
        std::snprintf(b1, sizeof b1, "%.1f%% (%u)",
                      n ? 100.0 * under_1s / n : 0.0, under_1s);
        row("hold < 1 s", b1);
        std::snprintf(b2, sizeof b2, "%.1f%% (%u)",
                      n ? 100.0 * zero_slip / n : 0.0, zero_slip);
        row("zero adverse slip (entry+exit)", b2);
        std::snprintf(b3, sizeof b3, "%.1f%% (%u)",
                      n ? 100.0 * wins / n : 0.0, wins);
        row("win rate", b3);
        std::snprintf(b4, sizeof b4, "%.1f ms",
                      n ? sum_hold / n : 0.0);
        row("average hold", b4);
        std::snprintf(b5, sizeof b5, "%+.2f pt / %+.2f",
                      n ? sum_points / n : 0.0,
                      n ? sum_currency / n : 0.0);
        row("average P&L per close", b5);
        ImGui::EndTable();
    }

    ImGui::Spacing();
    section_label("HOLD-DURATION BUCKETS");
    if (ImGui::BeginTable("ws_disc_buckets", 7,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("hold");
        ImGui::TableSetupColumn("trades");
        ImGui::TableSetupColumn("share");
        ImGui::TableSetupColumn("win %");
        ImGui::TableSetupColumn("avg pt");
        ImGui::TableSetupColumn("avg $");
        ImGui::TableSetupColumn("zero slip %");
        ImGui::TableHeadersRow();
        for (int i = 0; i < 9; ++i) {
            const DiscAgg& a = buckets[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(kDefs[i].label);
            ImGui::TableNextColumn();
            right_text("%u", a.n);
            ImGui::TableNextColumn();
            right_text("%.1f%%", n ? 100.0 * a.n / n : 0.0);
            ImGui::TableNextColumn();
            right_text("%.1f", a.n ? 100.0 * a.wins / a.n : 0.0);
            ImGui::TableNextColumn();
            right_text("%+.2f", a.n ? a.pnl_points / a.n : 0.0);
            ImGui::TableNextColumn();
            right_text("%+.2f", a.n ? a.pnl_currency / a.n : 0.0);
            ImGui::TableNextColumn();
            right_text("%.1f", a.n ? 100.0 * a.zero_slip / a.n : 0.0);
        }
        ImGui::EndTable();
    }

    ImGui::Spacing();
    if (ImGui::Button("EXPORT DISCOVERY CSV", ImVec2(190, 26))) {
        SYSTEMTIME sys{};
        GetSystemTime(&sys);
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                      sys.wYear, sys.wMonth, sys.wDay, sys.wHour,
                      sys.wMinute, sys.wSecond);
        const std::string path =
            ui_state_dir() + "\\discovery_" + ws_safe_tag(e.name) + "_" +
            stamp + ".csv";
        std::ofstream out(path, std::ios::trunc);
        if (!out) {
            g_disc_export_status = "CSV not saved: cannot open " + path;
        } else {
            out << "metric,value\n";
            out << "engine," << e.name << "\n";
            out << "symbol," << e.symbol << "\n";
            out << "journal," << (journal_ok ? "v1" : "audit-fallback")
                << "\n";
            out << "confirmed_closes," << n << "\n";
            out << "hold_lt_100ms_pct,"
                << (n ? 100.0 * under_100 / n : 0.0) << "\n";
            out << "hold_lt_1s_pct,"
                << (n ? 100.0 * under_1s / n : 0.0) << "\n";
            out << "zero_slip_pct,"
                << (n ? 100.0 * zero_slip / n : 0.0) << "\n";
            out << "win_pct," << (n ? 100.0 * wins / n : 0.0)
                << "\n";
            out << "fast_loss_pct,"
                << (n ? 100.0 * fast_loss / n : 0.0) << "\n";
            out << "avg_hold_ms," << (n ? sum_hold / n : 0.0) << "\n";
            out << "avg_points," << (n ? sum_points / n : 0.0) << "\n";
            out << "avg_currency," << (n ? sum_currency / n : 0.0)
                << "\n";
            out << "bucket,trades,share_pct,wins,win_pct,"
                   "avg_points,avg_currency,zero_slip_pct\n";
            for (int i = 0; i < 9; ++i) {
                const DiscAgg& a = buckets[i];
                out << kDefs[i].label << ',' << a.n << ','
                    << (n ? 100.0 * a.n / n : 0.0) << ',' << a.wins
                    << ',' << (a.n ? 100.0 * a.wins / a.n : 0.0)
                    << ',' << (a.n ? a.pnl_points / a.n : 0.0)
                    << ',' << (a.n ? a.pnl_currency / a.n : 0.0)
                    << ',' << (a.n ? 100.0 * a.zero_slip / a.n : 0.0)
                    << '\n';
            }
            g_disc_export_status = out
                ? "saved " + std::to_string(n) + " closes -> " + path
                : "CSV write failed: " + path;
        }
    }
    if (!g_disc_export_status.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", g_disc_export_status.c_str());
    }
    ImGui::SameLine(0.0f, 18.0f);
    if (ImGui::Button("READ summary_trades.csv", ImVec2(220, 26)))
        (void)read_trace_csv("summary_trades.csv", g_disc_rows,
                            g_disc_rows_status, 64);
    if (!g_disc_rows_status.empty())
        ImGui::TextDisabled("%s", g_disc_rows_status.c_str());
    if (!g_disc_rows.empty()) {
        ImGui::Spacing();
        section_label("SESSION SUMMARY - summary_trades.csv");
        const auto& header = g_disc_rows[0];
        std::size_t engine_row = g_disc_rows.size();
        for (std::size_t r = 1; r < g_disc_rows.size(); ++r) {
            if (!g_disc_rows[r].empty() &&
                std::strcmp(g_disc_rows[r][0].c_str(), e.name) == 0) {
                engine_row = r;
                break;
            }
        }
        if (engine_row >= g_disc_rows.size()) {
            if (g_disc_rows.size() <= 1)
                ImGui::TextDisabled(
                    "summary_trades.csv has a header but no closed-trade "
                    "rows (zero-trade session).");
            else
                ImGui::TextDisabled("No row for %s in this session summary.",
                                    e.name);
        } else if (ImGui::BeginTable("ws_disc_session", 2,
                                     ImGuiTableFlags_Borders |
                                         ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("field",
                                     ImGuiTableColumnFlags_WidthFixed, 170.0f);
            ImGui::TableSetupColumn(
                "value", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            const auto& values = g_disc_rows[engine_row];
            const std::size_t count =
                std::min<std::size_t>(header.size(), values.size());
            for (std::size_t c = 0; c < count; ++c) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", header[c].c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(values[c].c_str());
            }
            ImGui::EndTable();
        }
        ImGui::TextDisabled("toxic_pct uses all closes as the denominator "
                            "and only the fast losing closes as numerator; "
                            "slow losses cannot raise it.");
    }
}

// L3b: Latency subtab. Reads state/exec_latency.csv (engine-written, off the
// send path) and shows the three-stage time + slip, so the operator sees
// engine->broker accept (net, co-location candidate) vs accepted->deal (blank,
// broker matching) vs total, per fill, plus rolling averages.
void draw_ws_latency() {
    static std::string status = "press Refresh";
    static std::vector<std::vector<std::string>> rows;
    static double avg_net = 0, avg_blank = 0, avg_total = 0;
    static double avg_slip_net = 0, avg_slip_blank = 0, avg_slip_total = 0;
    static int slow_blank = 0;
    static int samples = 0;

    ImGui::TextDisabled(
        "Blank-spot latency: engine send -> broker accept (net) -> deal (blank). "
        "Written by the engine to state/exec_latency.csv after each fill.");
    if (ImGui::Button("Refresh##lat_refresh")) {
        rows.clear();
        std::ifstream in("state/exec_latency.csv", std::ios::binary);
        if (!in) {
            status = "not found: state/exec_latency.csv (run a live EA session)";
            samples = 0;
        } else {
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                rows.push_back(parse_csv_line(line));
            }
            status = rows.empty() ? "empty"
                                  : (std::to_string(rows.size() - 1) +
                                     " fill row(s)");
        }
        // Aggregate (skip header row 0). Columns:
        // done_ns[0],send_utc[1],engine[2],symbol[3],id[4],rtt_ms[5],net_ms[6],
        // accept_ms[7],blank_ms[8],deal_ms[9],send_px[10],acc_px[11],
        // deal_px[12],slip_net[13],slip_blank[14],slip_total[15],otype[16]
        double sn = 0, sb = 0, st = 0, ss_n = 0, ss_b = 0, ss_t = 0;
        int n = 0, slow = 0;
        for (std::size_t i = 1; i < rows.size(); ++i) {
            const auto& r = rows[i];
            if (r.size() < 16) continue;
            auto num = [](const std::string& s) {
                try { return std::stod(s); } catch (...) { return 0.0; }
            };
            const double net = num(r[6]);
            const double blank = num(r[8]);
            const double total = num(r[5]);
            if (net > 0) { sn += net; ++n; }
            if (blank > 0) { sb += blank; if (blank > 300) ++slow; }
            if (total > 0) st += total;
            ss_n += num(r[13]);
            ss_b += num(r[14]);
            ss_t += num(r[15]);
        }
        samples = n;
        avg_net = n ? sn / n : 0;
        avg_blank = n ? sb / n : 0;
        avg_total = (rows.size() > 1) ? st / (rows.size() - 1) : 0;
        avg_slip_net = n ? ss_n / n : 0;
        avg_slip_blank = n ? ss_b / n : 0;
        avg_slip_total = (rows.size() > 1) ? ss_t / (rows.size() - 1) : 0;
        slow_blank = slow;
    }
    ImGui::SameLine();
    if (ImGui::Button("Clear / Reset log##lat_clear")) {
        // Rotate the CSV to a timestamped .bak and clear the in-memory view.
        // The engine appends with a fresh header on the next fill, so we do not
        // truncate a file the engine still holds open.
        std::error_code ec;
        const std::string src = "state/exec_latency.csv";
        if (std::filesystem::exists(src, ec)) {
            const auto stamp = std::to_string(
                static_cast<unsigned long long>(std::time(nullptr)));
            const std::string bak = "state/exec_latency." + stamp + ".bak.csv";
            std::filesystem::rename(src, bak, ec);
            status = ec ? ("clear failed: " + ec.message())
                        : ("log reset -> " + bak);
        } else {
            status = "nothing to clear";
        }
        rows.clear();
        samples = 0;
        avg_net = avg_blank = avg_total = 0;
        avg_slip_net = avg_slip_blank = avg_slip_total = 0;
        slow_blank = 0;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", status.c_str());
    if (samples > 0) {
        ImGui::Spacing();
        ImGui::Text("avg net (engine->accept) : %6.1f ms   slip %+.2f pt",
                    avg_net, avg_slip_net);
        ImGui::Text("avg blank (accept->deal) : %6.1f ms   slip %+.2f pt%s",
                    avg_blank, avg_slip_blank,
                    slow_blank > 0 ? "   [>300ms seen: broker slow]" : "");
        ImGui::Text("avg total (engine->deal): %6.1f ms   slip %+.2f pt",
                    avg_total, avg_slip_total);
        ImGui::TextDisabled(
            "net large -> co-locate engine+terminal near broker; "
            "blank large -> broker matching is the cost (consider another broker).");
    }
    ImGui::Separator();
    if (ImGui::BeginTable("##lat_tbl", 11,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingFixedFit |
                              ImGuiTableFlags_ScrollY,
                          ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 18))) {
        const char* hdr[] = {"send(UTC)", "sym", "net ms", "blank ms",
                             "deal ms", "total ms", "type", "send px",
                             "acc px", "deal px", "slip pt"};
        for (const char* c : hdr) ImGui::TableSetupColumn(c);
        ImGui::TableHeadersRow();
        // newest last: show in reverse so the latest fill is on top
        for (std::size_t idx = rows.size(); idx-- > 1;) {
            const auto& r = rows[idx];
            if (r.size() < 16) continue;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(r[1].c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(r[3].c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%s", r[6].c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%s", r[8].c_str());
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%s", r[9].c_str());
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%s", r[5].c_str()); // total rtt ms
            ImGui::TableSetColumnIndex(6);
            ImGui::TextUnformatted(r.size() > 16 ? r[16].c_str() : "-");
            ImGui::TableSetColumnIndex(7);
            ImGui::Text("%s", r[10].c_str());
            ImGui::TableSetColumnIndex(8);
            ImGui::Text("%s", r[11].c_str());
            ImGui::TableSetColumnIndex(9);
            ImGui::Text("%s", r[12].c_str());
            ImGui::TableSetColumnIndex(10);
            ImGui::TextUnformatted(r[15].empty() ? "-" : r[15].c_str());
        }
        ImGui::EndTable();
    }
}

void draw_ws_log(const hft::UiEngineMeta& e) {
    static bool all_engines = false;
    ImGui::Checkbox("All engines", &all_engines);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(240.0f);
    ImGui::InputTextWithHint("##ws_log_filter", "filter text", g_ws.filter,
                            IM_ARRAYSIZE(g_ws.filter));
    ImGui::SameLine();
    if (ImGui::Button("Clear", ImVec2(70, 24))) g_ws.filter[0] = '\0';

    if (ImGui::BeginTable("ws_log", 4,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("utc", ImGuiTableColumnFlags_WidthFixed, 215.0f);
        ImGui::TableSetupColumn("engine", ImGuiTableColumnFlags_WidthFixed,
                                120.0f);
        ImGui::TableSetupColumn("kind", ImGuiTableColumnFlags_WidthFixed,
                                72.0f);
        ImGui::TableSetupColumn("text", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        int shown = 0;
        for (int n = static_cast<int>(g_audit_tail_len) - 1;
             n >= 0 && shown < 300; --n) {
            const auto& ev = g_audit_tail[n];
            if (!all_engines && ev.engine[0] != '\0' &&
                std::strcmp(ev.engine, e.name) != 0)
                continue;
            if (!contains_ci(ev.text, g_ws.filter)) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char ts[64];
            format_utc(ev.ts_ns, ts, sizeof(ts));
            ImGui::TextDisabled("%s", ts);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(ev.engine[0] ? ev.engine : "system");
            ImGui::TableNextColumn();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(
                                   audit_kind_color(ev.kind)),
                               "%s", audit_kind_name(ev.kind));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(ev.text);
            ++shown;
        }
        if (shown == 0) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("No log events match the filter.");
        }
        ImGui::EndTable();
    }
}

void draw_ws_debug(const hft::UiSnapshot& s, const hft::UiMetaBlob& m,
                   const hft::UiEngineMeta& e, bool meta_fresh, bool live,
                   const char* ns, bool observer, bool can_control,
                   std::uint64_t ui_now) {
    const hft::UiSnapshot::Sym* sym = nullptr;
    for (std::size_t k = 0; k < hft::kUiSymSlots; ++k) {
        if (s.sym[k].active && std::strcmp(s.sym[k].name, e.symbol) == 0) {
            sym = &s.sym[k];
            break;
        }
    }
    if (ImGui::BeginTable("ws_debug", 2,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed,
                                190.0f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        const auto row = [&](const char* key, const std::string& value) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", key);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(value.c_str());
        };
        char buf[96];

        row("namespace", ns != nullptr && ns[0] ? std::string(ns)
                                               : std::string("(default)"));
        row("role", observer ? "OBSERVER (read-only)" : "CONTROL");
        row("command ring", can_control ? "writable" : "unavailable");
        row("snapshot live", live ? "yes" : "no");
        std::snprintf(buf, sizeof(buf), "%.1f ms",
                      static_cast<double>(ui_now - s.ts_ns) / 1e6);
        row("snapshot age", buf);
        std::snprintf(buf, sizeof(buf), "%.1f ms",
                      static_cast<double>(ui_now - m.ts_ns) / 1e6);
        row("meta age", meta_fresh ? buf : "stale / absent");
        row("engine build", m.build);
        std::snprintf(buf, sizeof(buf), "%u", m.pid);
        row("engine pid", buf);
        row("mode / env", std::string(m.mode) + " / " + m.env);
        row("account", m.account);
        row("host", m.host);
        std::snprintf(buf, sizeof(buf), "%.5f",
                      static_cast<double>(m.point_px) / 1e8);
        row("point", buf);
        std::snprintf(buf, sizeof(buf), "%d ms", m.stale_ms);
        row("feed stale limit", buf);

        row("engine", e.name);
        row("symbol / strategy", std::string(e.symbol) + " / " + e.strategy);
        row("kind", proc_kind_text(e.kind));
        row("state", engine_state_text(e));
        row("stopped / paused",
            std::string(e.stopped ? "yes" : "no") + " / " +
                (e.entries_paused ? "yes" : "no"));
        std::snprintf(buf, sizeof(buf), "%d", e.open_positions);
        row("open positions", buf);
        row("net / realized",
            fmt_lots(e.net_lots) + " / " + fmt_money_cents(e.realized_cents));
        std::snprintf(buf, sizeof(buf), "%llu / %llu / %llu / %llu",
                      static_cast<unsigned long long>(e.orders),
                      static_cast<unsigned long long>(e.fills),
                      static_cast<unsigned long long>(e.closes),
                      static_cast<unsigned long long>(e.signals));
        row("orders / fills / closes / signals", buf);
        std::snprintf(buf, sizeof(buf), "%+.2f pt / %d ms",
                      static_cast<double>(e.gap_x100) / 100.0,
                      e.spacing_remain_ms);
        row("gap / spacing remain", buf);
        std::snprintf(buf, sizeof(buf), "%s %d above / %d consec",
                      e.exec_blocked ? "BLOCKED" : "SAFE", e.exec_total,
                      e.exec_consec);
        row("execution guard", buf);
        std::snprintf(buf, sizeof(buf), "%s %d above / %d consec",
                      e.slip_blocked ? "BLOCKED" : "SAFE", e.slip_total,
                      e.slip_consec);
        row("slippage guard", buf);

        const auto feed_rows = [&](const char* side,
                                   const hft::UiFeedMeta& f) {
            row((std::string(side) + " source").c_str(), f.source);
            row((std::string(side) + " state").c_str(),
                std::string(feed_state_text(feed_state_code(
                    f, ui_now, m.stale_ms))) +
                    (f.connected ? " / connected" : " / down") +
                    (f.subscribed ? " / subscribed" : " / not subscribed"));
            row((std::string(side) + " bid/ask").c_str(),
                fmt_px(f.bid_px, f.price_digits) + " / " +
                    fmt_px(f.ask_px, f.price_digits));
            std::snprintf(buf, sizeof(buf), "%d pt / tps %s / age %s",
                          f.spread_pts,
                          fmt_tps(f.tps_x10).c_str(),
                          fmt_age_ms(feed_age_ms(f, ui_now)).c_str());
            row((std::string(side) + " spread").c_str(), buf);
        };
        feed_rows("fast", e.fast);
        feed_rows("slow", e.slow);

        std::snprintf(buf, sizeof(buf), "%llu / %llu",
                      static_cast<unsigned long long>(s.ticks_popped),
                      static_cast<unsigned long long>(s.ticks_pushed));
        row("ticks popped / pushed", buf);
        std::snprintf(buf, sizeof(buf),
                      "%llu / %llu / %llu / risk %llu / stale %llu",
                      static_cast<unsigned long long>(s.orders_sent),
                      static_cast<unsigned long long>(s.fills),
                      static_cast<unsigned long long>(s.rejects),
                      static_cast<unsigned long long>(s.risk_rejected),
                      static_cast<unsigned long long>(s.stale_gated));
        row("orders / fills / rejects", buf);
        const double avg_lat =
            s.latency_n ? static_cast<double>(s.latency_sum_ns) /
                              static_cast<double>(s.latency_n) / 1e6
                        : 0.0;
        std::snprintf(buf, sizeof(buf), "%.3f / %.3f ms",
                      avg_lat,
                      static_cast<double>(s.latency_max_ns) / 1e6);
        row("latency avg / max", buf);
        row("uptime", fmt_uptime_ns(s.uptime_ns));
        std::snprintf(buf, sizeof(buf), "%.2f / %.2f / %.2f ms",
                      static_cast<double>(g_frame_stats.last_ms),
                      static_cast<double>(g_frame_stats.avg_ms),
                      static_cast<double>(g_frame_stats.max_ms));
        row("ui cpu work last / avg / max", buf);
        std::snprintf(buf, sizeof(buf), "%.2f ms (%.1f fps)",
                      static_cast<double>(g_frame_stats.interval_ms),
                      g_frame_stats.interval_ms > 0.05f
                          ? 1000.0 / static_cast<double>(
                                         g_frame_stats.interval_ms)
                          : 0.0);
        row("ui frame interval / fps", buf);
        std::snprintf(buf, sizeof(buf), "%u frames / %u processors",
                      g_frame_stats.samples, m.engine_count);
        row("ui frames sampled", buf);
        row("snapshot processor",
            std::string(proc_kind_text(s.proc_kind)) + " " + s.proc_name +
                " / " + s.proc_symbol);
        if (sym != nullptr) {
            row("symbol book net", fmt_lots(sym->net_lots));
            std::snprintf(buf, sizeof(buf), "%llu / %llu / %llu / %llu",
                          static_cast<unsigned long long>(sym->orders),
                          static_cast<unsigned long long>(sym->fills),
                          static_cast<unsigned long long>(sym->rejects),
                          static_cast<unsigned long long>(sym->closes));
            row("symbol orders/fills/rej/cls", buf);
            row("symbol realized", fmt_money_cents(sym->realized_cents));
        } else {
            row("symbol book", "not present in snapshot");
        }
        ImGui::EndTable();
    }

    // UI-P1: one-row gate matrix, derived from meta v1. It is a snapshot of
    // THIS frame (or of the paused frame); nothing here feeds back to trading.
    struct DebugTickView {
        std::uint64_t ts_ns = 0;
        double fast_bid = 0.0, fast_ask = 0.0;
        double slow_bid = 0.0, slow_ask = 0.0;
        double gap_buy = 0.0, gap_sell = 0.0;
        double shift = 0.0, strategy_gap = 0.0, threshold = 0.0;
        std::int64_t fast_age_ms = -1, slow_age_ms = -1;
        std::int32_t fast_spread = 0, slow_spread = 0;
        double fast_tps = 0.0, slow_tps = 0.0;
        bool feeds_fresh = false, entries_enabled = false;
        bool entries_paused = false, guards_ok = false;
        bool gap_ok = false, pass = false;
    };
    static DebugTickView dbg{};
    static bool dbg_pause = false;
    static std::string dbg_export_status;

    if (!dbg_pause && meta_fresh && m.point_px > 0) {
        const double point = static_cast<double>(m.point_px) / 1e8;
        dbg.ts_ns = m.ts_ns;
        dbg.fast_bid = static_cast<double>(e.fast.bid_px) / 1e8;
        dbg.fast_ask = static_cast<double>(e.fast.ask_px) / 1e8;
        dbg.slow_bid = static_cast<double>(e.slow.bid_px) / 1e8;
        dbg.slow_ask = static_cast<double>(e.slow.ask_px) / 1e8;
        dbg.gap_buy = (e.fast.bid_px - e.slow.ask_px) / point;
        dbg.gap_sell = (e.slow.bid_px - e.fast.ask_px) / point;
        const std::int64_t fast_mid = (e.fast.bid_px + e.fast.ask_px) / 2;
        const std::int64_t slow_mid = (e.slow.bid_px + e.slow.ask_px) / 2;
        dbg.shift = static_cast<double>(fast_mid - slow_mid) / point;
        dbg.strategy_gap = static_cast<double>(e.gap_x100) / 100.0;
        dbg.threshold = e.kind == 1
                            ? static_cast<double>(s.one_leg.min_gap_pts)
                            : 0.0;
        dbg.fast_age_ms = feed_age_ms(e.fast, ui_now);
        dbg.slow_age_ms = feed_age_ms(e.slow, ui_now);
        dbg.fast_spread = e.fast.spread_pts;
        dbg.slow_spread = e.slow.spread_pts;
        dbg.fast_tps = static_cast<double>(e.fast.tps_x10) / 10.0;
        dbg.slow_tps = static_cast<double>(e.slow.tps_x10) / 10.0;
        dbg.feeds_fresh =
            feed_state_code(e.fast, ui_now, m.stale_ms) == 2 &&
            feed_state_code(e.slow, ui_now, m.stale_ms) == 2;
        dbg.entries_enabled =
            m.entries_enabled != 0 && !m.entries_paused;
        dbg.entries_paused =
            m.entries_paused != 0 || e.entries_paused != 0 ||
            e.stopped != 0;
        dbg.guards_ok = e.exec_blocked == 0 && e.slip_blocked == 0;
        dbg.gap_ok = e.kind == 1
                        ? (dbg.gap_buy >= dbg.threshold ||
                           dbg.gap_sell >= dbg.threshold)
                        : true;
        dbg.pass = dbg.feeds_fresh && dbg.entries_enabled &&
                   !dbg.entries_paused && dbg.guards_ok && dbg.gap_ok;
    }

    ImGui::Spacing();
    section_label("PER-TICK GATE MATRIX");
    ImGui::Checkbox("Pause matrix", &dbg_pause);
    ImGui::SameLine(0.0f, 18.0f);
    if (ImGui::Button("EXPORT CSV", ImVec2(110, 24))) {
        SYSTEMTIME st{};
        GetSystemTime(&st);
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                      st.wYear, st.wMonth, st.wDay, st.wHour,
                      st.wMinute, st.wSecond);
        const std::string path =
            ui_state_dir() + "\\debug_" + ws_safe_tag(e.name) + "_" +
            stamp + ".csv";
        std::ofstream out(path, std::ios::trunc);
        if (!out) {
            dbg_export_status = "export failed: " + path;
        } else {
            out << "utc,engine,symbol,fast_bid,fast_ask,slow_bid,"
                   "slow_ask,gap_buy_pts,gap_sell_pts,shift_pts,"
                   "strategy_gap_pts,threshold_pts,fast_spread_pts,"
                   "slow_spread_pts,fast_tps,slow_tps,fast_age_ms,"
                   "slow_age_ms,feeds_fresh,entries_enabled,"
                   "entries_paused,guards_ok,gap_ok,pass\n";
            char utc[40];
            format_utc(dbg.ts_ns, utc, sizeof(utc));
            out << utc << ",\"" << e.name << "\",\"" << e.symbol << "\","
                << dbg.fast_bid << ',' << dbg.fast_ask
                << ',' << dbg.slow_bid << ',' << dbg.slow_ask
                << ',' << dbg.gap_buy << ',' << dbg.gap_sell
                << ',' << dbg.shift << ',' << dbg.strategy_gap
                << ',' << dbg.threshold << ',' << dbg.fast_spread
                << ',' << dbg.slow_spread << ',' << dbg.fast_tps
                << ',' << dbg.slow_tps << ',' << dbg.fast_age_ms
                << ',' << dbg.slow_age_ms << ','
                << (dbg.feeds_fresh ? 1 : 0) << ','
                << (dbg.entries_enabled ? 1 : 0) << ','
                << (dbg.entries_paused ? 1 : 0) << ','
                << (dbg.guards_ok ? 1 : 0) << ','
                << (dbg.gap_ok ? 1 : 0) << ','
                << (dbg.pass ? 1 : 0) << '\n';
            dbg_export_status =
                out ? "saved -> " + path : "write failed: " + path;
        }
    }
    if (!dbg_export_status.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", dbg_export_status.c_str());
    }

    if (dbg.ts_ns == 0) {
        ImGui::TextDisabled("No meta sample yet - relaunch hft_mvp with "
                            "meta v1 to populate this matrix.");
    } else if (ImGui::BeginTable("ws_debug_gates", 3,
                                 ImGuiTableFlags_Borders |
                                     ImGuiTableFlags_RowBg |
                                     ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("gate", ImGuiTableColumnFlags_WidthFixed,
                                170.0f);
        ImGui::TableSetupColumn("value",
                                ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("state", ImGuiTableColumnFlags_WidthFixed,
                                76.0f);
        ImGui::TableHeadersRow();
        char value[128];
        char ts[16];
        format_utc_short(dbg.ts_ns, ts, sizeof(ts));
        const auto gate = [&](const char* name, const std::string& val,
                              bool ok) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", name);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(val.c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(ok ? kColPositive
                                                  : kColNegative),
                "%s", ok ? "PASS" : "BLOCK");
        };
        gate("sample utc", ts, true);
        std::snprintf(value, sizeof(value), "%.5f / %.5f", dbg.fast_bid,
                      dbg.fast_ask);
        gate("fast bid / ask", value, dbg.feeds_fresh);
        std::snprintf(value, sizeof(value), "%.5f / %.5f", dbg.slow_bid,
                      dbg.slow_ask);
        gate("slow bid / ask", value, dbg.feeds_fresh);
        std::snprintf(value, sizeof(value), "%+.2f pt", dbg.shift);
        gate("mid shift fast-slow", value, dbg.feeds_fresh);
        std::snprintf(value, sizeof(value), "%+.2f / %+.2f pt",
                      dbg.gap_buy, dbg.gap_sell);
        gate("gap buy / sell", value, dbg.gap_ok);
        std::snprintf(value, sizeof(value), "%.2f pt", dbg.threshold);
        gate("min open threshold", value, true);
        std::snprintf(value, sizeof(value), "%.2f pt", dbg.strategy_gap);
        gate("strategy dev metric", value, true);
        std::snprintf(value, sizeof(value), "%d / %d pt   %.1f / %.1f tps",
                      dbg.fast_spread, dbg.slow_spread, dbg.fast_tps,
                      dbg.slow_tps);
        gate("spread / tps", value, dbg.feeds_fresh);
        std::snprintf(value, sizeof(value), "%lld / %lld ms",
                      static_cast<long long>(dbg.fast_age_ms),
                      static_cast<long long>(dbg.slow_age_ms));
        gate("tick age", value, dbg.feeds_fresh);
        gate("entries enabled", dbg.entries_enabled ? "yes" : "no",
             dbg.entries_enabled);
        gate("entries / engine hold", dbg.entries_paused ? "held" : "no",
             !dbg.entries_paused);
        gate("execution / slippage guards",
             dbg.guards_ok ? "SAFE" : "PAUSED - RESTART REQUIRED",
             dbg.guards_ok);
        gate("gap gate", dbg.gap_ok ? "met" : "not met", dbg.gap_ok);
        ImGui::EndTable();
    }
}

bool draw_ws_settings(const hft::UiMetaBlob& m, const hft::UiEngineMeta& e,
                      int sel, const char* ns, bool observer) {
    bool open_processors = false;

    section_label("CHART");
    ImGui::TextDisabled("Window");
    ImGui::SameLine();
    ImGui::RadioButton("30 s", &g_ws.span_sec, 30);
    ImGui::SameLine();
    ImGui::RadioButton("60 s", &g_ws.span_sec, 60);
    ImGui::SameLine();
    ImGui::RadioButton("120 s", &g_ws.span_sec, 120);
    ImGui::Checkbox("Hold chart (stop sampling)", &g_ws.hold);
    ImGui::SameLine();
    if (ImGui::Button("Reset history", ImVec2(120, 24))) ws_reset_all();
    if (sel >= 0 && sel < static_cast<int>(hft::kUiMetaMaxEngines))
        ImGui::TextDisabled("samples %zu / %zu (10 Hz, fixed ring)",
                            g_ws_hist[sel].count, kWsSamples);
    ImGui::TextDisabled("Hold freezes the chart; it does not pause the engine.");

    ImGui::Spacing();
    section_label("PROCESSOR");
    if (ImGui::BeginTable("ws_set_id", 2, ImGuiTableFlags_Borders |
                                               ImGuiTableFlags_RowBg |
                                               ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed,
                                150.0f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        const auto row = [&](const char* key, const std::string& value) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", key);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(value.c_str());
        };
        char buf[96];
        row("name", e.name);
        row("symbol", e.symbol);
        row("strategy", e.strategy);
        row("kind", proc_kind_text(e.kind));
        row("state", engine_state_text(e));
        row("net", fmt_lots(e.net_lots));
        row("realized", fmt_money_cents(e.realized_cents));
        std::snprintf(buf, sizeof(buf), "%d", e.open_positions);
        row("open positions", buf);
        std::snprintf(buf, sizeof(buf), "%d ms", e.spacing_remain_ms);
        row("order spacing", buf);
        std::snprintf(buf, sizeof(buf), "%.5f",
                      static_cast<double>(m.point_px) / 1e8);
        row("point", buf);
        row("host", m.host);
        row("account", m.account);
        row("namespace", ns != nullptr && ns[0] ? std::string(ns)
                                                : std::string("(default)"));
        row("role", observer ? "OBSERVER (read-only)" : "CONTROLLER");
        ImGui::EndTable();
    }

    ImGui::Spacing();
    section_label("CONTROL LOCATION");
    ImGui::TextWrapped(
        "START/STOP processor, pause/resume entries and the armed flatten "
        "buttons live in Processors. This workspace never sends an order on "
        "its own; it is a read-only diagnostic surface.");
    if (ImGui::Button("Open in Processors", ImVec2(170, 26)))
        open_processors = true;
    return open_processors;
}

void format_minute_of_day(int minute, char* out, std::size_t out_len) {
    if (minute < 0 || minute > 1439) {
        std::snprintf(out, out_len, "--:--");
        return;
    }
    std::snprintf(out, out_len, "%02d:%02d", minute / 60, minute % 60);
}

void draw_ws_schedule(const hft::UiScheduleBlob& b, bool ok, bool fresh,
                      hft::Nanos now,
                      const hft::UiScheduleBlobV2& b2, bool v2_ok,
                      const hft::UiInstanceBlobV3* tabs, bool tabs_ok,
                      hft::UiScheduleEditWriter* editor, bool can_edit) {
    section_label("ENTRY SCHEDULE - LOCAL ZONE");
    if (!ok) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                           "SCHEDULE MAPPING OFF");
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                               ImGui::GetContentRegionAvail().x);
        ImGui::TextDisabled(
            "The running engine does not publish hft_ui_schedule_v1. The "
            "entry gate is UNKNOWN here; this view never assumes entries are "
            "open. Relaunch the engine with a build that includes the S20 "
            "scheduler. Exits still run in the engine.");
        ImGui::PopTextWrapPos();
        return;
    }

    const ImU32 col = schedule_state_color(b.state);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(col), "%s",
                       schedule_state_label(b.state));
    ImGui::SameLine();
    ImGui::TextDisabled("engine-wide | new entries only");
    if (!fresh) {
        ImGui::SameLine();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColWarnFg), "STALE");
    }
    ImGui::Spacing();

    if (ImGui::BeginTable("ws_sched", 2, ImGuiTableFlags_Borders |
                                                    ImGuiTableFlags_RowBg |
                                                    ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed, 160.0f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        const auto row = [&](const char* key, const std::string& value) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", key);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(value.c_str());
        };
        char buf[128];
        char t0[8];
        char t1[8];
        if (b.start_min == b.end_min) {
            row("working hours", "all day on selected days");
        } else {
            format_minute_of_day(b.start_min, t0, sizeof(t0));
            format_minute_of_day(b.end_min, t1, sizeof(t1));
            std::snprintf(buf, sizeof(buf), "%s - %s UTC", t0, t1);
            row("working hours", buf);
            row("inclusive", "start minute");
            row("exclusive", "end minute (overnight ok)");
        }
        std::string days;
        static const char* kDayNames[7] = {"Mon", "Tue", "Wed", "Thu", "Fri",
                                          "Sat", "Sun"};
        for (int i = 0; i < 7; ++i) {
            if (((b.days_mask >> i) & 1u) != 0) {
                if (!days.empty()) days += ", ";
                days += kDayNames[i];
            }
        }
        row("days", days.empty() ? std::string("(none)") : days);
        row("news blackouts", std::to_string(b.news_count));
        if (b.next_change_ns > 0) {
            char utc[64];
            format_utc(static_cast<std::uint64_t>(b.next_change_ns), utc,
                       sizeof(utc));
            std::uint64_t delta_s = 0;
            if (static_cast<std::uint64_t>(b.next_change_ns) >
                static_cast<std::uint64_t>(now))
                delta_s =
                    (static_cast<std::uint64_t>(b.next_change_ns) -
                     static_cast<std::uint64_t>(now)) /
                    1000000000ULL;
            char eta[40];
            if (delta_s >= 3600)
                std::snprintf(eta, sizeof(eta), "%lluh %02llum",
                              static_cast<unsigned long long>(delta_s / 3600),
                              static_cast<unsigned long long>(
                                  (delta_s % 3600) / 60));
            else if (delta_s >= 60)
                std::snprintf(eta, sizeof(eta), "%llum %02llus",
                              static_cast<unsigned long long>(delta_s / 60),
                              static_cast<unsigned long long>(delta_s % 60));
            else
                std::snprintf(eta, sizeof(eta), "%llus",
                              static_cast<unsigned long long>(delta_s));
            std::snprintf(buf, sizeof(buf), "%s (in %s)", utc, eta);
            row("next change", buf);
        } else {
            row("next change", "none within 8 days / disabled");
        }
        ImGui::EndTable();
    }

    if (b.news_count > 0) {
        ImGui::Spacing();
        ImGui::TextDisabled("NEWS / EVENT BLACKOUTS (absolute UTC)");
        if (ImGui::BeginTable("ws_sched_news", 3,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("start");
            ImGui::TableSetupColumn("end");
            ImGui::TableSetupColumn("status");
            ImGui::TableHeadersRow();
            const std::uint32_t n =
                b.news_count < hft::ScheduleConfig::kMaxNews
                    ? b.news_count
                    : hft::ScheduleConfig::kMaxNews;
            for (std::uint32_t i = 0; i < n; ++i) {
                char s0[64];
                char s1[64];
                format_utc(static_cast<std::uint64_t>(b.news[i].start_ns), s0,
                           sizeof(s0));
                format_utc(static_cast<std::uint64_t>(b.news[i].end_ns), s1,
                           sizeof(s1));
                const char* st = "PASSED";
                ImU32 sc = kColMutedFg;
                if (static_cast<std::uint64_t>(now) <
                    static_cast<std::uint64_t>(b.news[i].start_ns)) {
                    st = "UPCOMING";
                    sc = kColAccent;
                } else if (static_cast<std::uint64_t>(now) <
                           static_cast<std::uint64_t>(b.news[i].end_ns)) {
                    st = "ACTIVE";
                    sc = kColWarnFg;
                }
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(s0);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(s1);
                ImGui::TableNextColumn();
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(sc), "%s",
                                   st);
            }
            ImGui::EndTable();
        }
    } else {
        ImGui::TextDisabled("No news/event blackouts configured.");
    }
    ImGui::Spacing();
    ImGui::TextWrapped(
        "CLOSED, HOLIDAY and NEWS BLACKOUT block NEW entries only. Exits, "
        "TP/SL, holding-time policies and the watchdog keep running. This "
        "summary is read-only; the live editor below changes process memory "
        "only and never writes the repo config.");
    hft::ui::draw_schedule_editor(b2, v2_ok, tabs, tabs_ok, editor,
                                 can_edit, now);
}

void draw_ws_options(const hft::UiMetaBlob& m, bool has_meta, const char* ns,
                     bool observer, bool can_control, int& nav_tab) {
    section_label("LAYOUT PRESETS");
    const float preset_w = 96.0f * g_font_scale;
    const float preset_h = 28.0f * g_font_scale;
    if (ImGui::Button("Trade", ImVec2(preset_w, preset_h)))
        apply_ui_preset(0, nav_tab);
    ImGui::SameLine();
    if (ImGui::Button("Analyse", ImVec2(preset_w, preset_h)))
        apply_ui_preset(1, nav_tab);
    ImGui::SameLine();
    if (ImGui::Button("Debug", ImVec2(preset_w, preset_h)))
        apply_ui_preset(2, nav_tab);
    ImGui::SameLine();
    ImGui::TextDisabled("Trade: Processors | Analyse: 120 s chart | Debug: "
                        "workspace debug");
    ImGui::TextDisabled("Presets persist outside the repo; they never touch "
                        "engine config or orders.");

    ImGui::Spacing();
    section_label("APPEARANCE / ACCESSIBILITY");
    ImGui::TextDisabled("Font scale (applied at the next frame)");
    for (const int s : {100, 125, 150}) {
        char lab[16];
        std::snprintf(lab, sizeof(lab), "%d%%", s);
        if (ImGui::RadioButton(lab, g_opts.font_scale == s)) {
            g_opts.font_scale = s;
            g_font_scale_pending = static_cast<float>(s) / 100.0f;
        }
        ImGui::SameLine();
    }
    ImGui::NewLine();
    if (ImGui::Checkbox("High contrast (brighter disabled text/borders, "
                       "yellow focus ring)",
                       &g_opts.high_contrast)) {
        g_ui_high_contrast = g_opts.high_contrast;
        apply_oled_theme();
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Compact density", &g_opts.compact_density)) {
        g_ui_compact = g_opts.compact_density;
        apply_oled_theme();
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Why-blocked line",
                        &g_opts.debug_gate_summary)) {
        save_ui_options();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Show the first gating reason under the engine "
                          "strip on every tab (read-only).");
    ImGui::Spacing();
    section_label("CLOCK");
    ImGui::TextDisabled(
        "Timestamps show server time with milliseconds. Display only; the "
        "engine stores UTC.");
    int tz = g_opts.display_tz != 0 ? 1 : 0;
    if (ImGui::RadioButton("UTC", tz == 0)) {
        g_opts.display_tz = 0;
        g_prefs_status = "clock: UTC";
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Server UTC+2 (EET, DST on)", tz == 1)) {
        g_opts.display_tz = 1;
        g_prefs_status = "clock: server EET (UTC+2/+3)";
    }
    ImGui::TextDisabled(
        "Server EET follows EU DST: UTC+2 in winter, UTC+3 in summer.");
    if (ImGui::Checkbox("Enable keyboard shortcuts (see F1)",
                        &g_opts.hotkeys_enabled))
        g_prefs_status = g_opts.hotkeys_enabled ? "hotkeys enabled"
                                                : "hotkeys disabled";
    ImGui::SameLine();
    if (ImGui::Checkbox("Sound on alert", &g_opts.sound_alerts))
        g_sound_alerts = g_opts.sound_alerts;
    if (ImGui::Checkbox("Detach Chart panel", &g_opts.detach_chart)) {}
    ImGui::SameLine();
    if (ImGui::Checkbox("Detach Orders panel", &g_opts.detach_orders)) {}
    ImGui::SameLine();
    if (ImGui::Button("RESET WINDOW LAYOUT",
                      ImVec2(220.0f * g_font_scale,
                             24.0f * g_font_scale))) {
        std::error_code ec;
        std::filesystem::remove(g_layout_ini_path, ec);
        g_prefs_status = ec ? "layout reset failed: " + ec.message()
                            : "layout file removed; restart to reset";
    }
    if (ImGui::Button("OPEN HELP / GLOSSARY",
                      ImVec2(220.0f * g_font_scale,
                             26.0f * g_font_scale)))
        g_help_open = true;
    ImGui::SameLine();
    if (ImGui::Button("COMMAND PALETTE",
                      ImVec2(190.0f * g_font_scale,
                             26.0f * g_font_scale))) {
        g_cmd_palette_open = true;
        g_cmd_palette_focus = true;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("F1 / Ctrl+K");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("F1 help/glossary | Ctrl+K command palette | "
                        "F5 start-stop (Processors) | "
                        "Ctrl+Shift+F arm FLATTEN ALL | Esc cancel arm");
    ImGui::TextDisabled("UI prefs: %s", ui_prefs_path().c_str());
    ImGui::TextDisabled("Window layout: %s", g_layout_ini_path.c_str());
    ImGui::PopTextWrapPos();

    ImGui::Spacing();
    section_label("STARTUP / CHART");
    const char* tab_names[] = {"Dashboard", "Processors", "Connections",
                               "Strategy Trading", "Orders / Audit",
                               "Backtester", "ML Lab", "Workspace", "Options"};
    ImGui::SetNextItemWidth(300.0f * g_font_scale);
    ImGui::Combo("Default tab on launch", &g_opts.start_tab, tab_names, 9);
    ImGui::SetNextItemWidth(300.0f * g_font_scale);
    ImGui::Combo("Workspace view", &g_opts.ws_view,
                 "Overview\0Chart\0Orders\0Log\0Debug\0Settings\0Schedule\0"
                 "Feed\0Discovery\0", 9);
    ImGui::RadioButton("30 s", &g_ws.span_sec, 30);
    ImGui::SameLine();
    ImGui::RadioButton("60 s", &g_ws.span_sec, 60);
    ImGui::SameLine();
    ImGui::RadioButton("120 s", &g_ws.span_sec, 120);
    ImGui::Checkbox("Hold chart", &g_ws.hold);
    if (ImGui::Button("Save preferences",
                      ImVec2(170.0f * g_font_scale,
                             26.0f * g_font_scale)))
        save_ui_options();
    ImGui::SameLine();
    if (ImGui::Button("Reload",
                      ImVec2(90.0f * g_font_scale,
                             26.0f * g_font_scale))) {
        load_ui_options();
        g_ui_high_contrast = g_opts.high_contrast;
        g_ui_compact = g_opts.compact_density;
        g_sound_alerts = g_opts.sound_alerts;
        g_font_scale_pending =
            static_cast<float>(g_opts.font_scale) / 100.0f;
        apply_oled_theme();
        nav_tab = g_opts.start_tab;
        g_ws_pending_view = g_opts.ws_view;
    }
    ImGui::TextDisabled("%s", g_prefs_status.c_str());
    ImGui::TextDisabled("file: %s", ui_prefs_path().c_str());
    ImGui::TextDisabled("No passwords or credentials are ever written here.");

    ImGui::Spacing();
    section_label("ENGINE IDENTITY - READ ONLY");
    if (!has_meta) {
        ImGui::TextDisabled("META OFF - identity diagnostics unavailable.");
    } else if (ImGui::BeginTable("ws_opts_eng", 2,
                                 ImGuiTableFlags_Borders |
                                     ImGuiTableFlags_RowBg |
                                     ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed,
                                150.0f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        const auto row = [&](const char* key, const std::string& value) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", key);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(value.c_str());
        };
        char buf[96];
        row("namespace", ns != nullptr && ns[0] ? std::string(ns)
                                                : std::string("(default)"));
        row("role", observer ? "OBSERVER (read-only)"
                             : (can_control ? "CONTROLLER" : "CONTROL OFF"));
        row("engine pid", std::to_string(m.pid));
        row("build", m.build);
        row("mode", m.mode);
        row("env", m.env);
        row("host", m.host);
        row("account", m.account);
        row("ready", m.ready ? "yes" : "no");
        row("entries enabled", m.entries_enabled ? "yes" : "no");
        row("entries paused", m.entries_paused ? "yes" : "no");
        std::snprintf(buf, sizeof(buf), "%.5f",
                      static_cast<double>(m.point_px) / 1e8);
        row("point", buf);
        std::snprintf(buf, sizeof(buf), "%d ms", m.stale_ms);
        row("stale limit", buf);
        ImGui::EndTable();
    }
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Included: S20 schedule, S21 options, S22 isolated "
                        "backtester.");
    ImGui::TextDisabled("Not included: S17 Copier, S18 Remote, S19 Clicker, "
                        "S23 Alerts.");
    ImGui::PopTextWrapPos();
}

enum : int {
    PCmd_TabDashboard = 0,
    PCmd_TabProcessors,
    PCmd_TabConnections,
    PCmd_TabStrategy,
    PCmd_TabOrdersAudit,
    PCmd_TabBacktester,
    PCmd_TabMlLab,
    PCmd_TabWorkspace,
    PCmd_TabOptions,
    PCmd_ViewOverview = 20,
    PCmd_ViewChart,
    PCmd_ViewOrders,
    PCmd_ViewDiscovery,
    PCmd_ViewLog,
    PCmd_ViewDebug,
    PCmd_ViewFeed,
    PCmd_ViewSettings,
    PCmd_ViewSchedule,
    PCmd_ToggleHelp = 40,
    PCmd_ToggleContrast,
    PCmd_CycleFont,
    PCmd_ToggleDensity,
    PCmd_ToggleDetachChart,
    PCmd_ToggleDetachOrders,
    PCmd_ToggleSound,
    PCmd_SavePrefs,
    PCmd_ResetLayout,
    PCmd_HotkeysOn,
};

struct PaletteCmd {
    const char* label;
    int         action;
};

const PaletteCmd kPaletteCmds[] = {
    {"Go: Dashboard", PCmd_TabDashboard},
    {"Go: Processors (the only trading controls)", PCmd_TabProcessors},
    {"Go: Connections", PCmd_TabConnections},
    {"Go: Strategy Trading (OneLeg / TwoLeg)", PCmd_TabStrategy},
    {"Go: Orders / Audit", PCmd_TabOrdersAudit},
    {"Go: Backtester", PCmd_TabBacktester},
    {"Go: ML Lab (offline train / evaluate)", PCmd_TabMlLab},
    {"Go: Processor workspace", PCmd_TabWorkspace},
    {"Go: Options", PCmd_TabOptions},
    {"Workspace: Overview", PCmd_ViewOverview},
    {"Workspace: Chart", PCmd_ViewChart},
    {"Workspace: Orders", PCmd_ViewOrders},
    {"Workspace: Trades Discovery", PCmd_ViewDiscovery},
    {"Workspace: Log", PCmd_ViewLog},
    {"Workspace: Debug gate matrix", PCmd_ViewDebug},
    {"Workspace: Feed speed compare", PCmd_ViewFeed},
    {"Workspace: Settings", PCmd_ViewSettings},
    {"Workspace: Schedule", PCmd_ViewSchedule},
    {"View: toggle high contrast", PCmd_ToggleContrast},
    {"View: cycle font scale 100/125/150", PCmd_CycleFont},
    {"View: toggle compact density", PCmd_ToggleDensity},
    {"Window: toggle detached Chart", PCmd_ToggleDetachChart},
    {"Window: toggle detached Orders", PCmd_ToggleDetachOrders},
    {"Alert: toggle sound", PCmd_ToggleSound},
    {"Help: quick start, glossary, hotkeys", PCmd_ToggleHelp},
    {"Preferences: save now", PCmd_SavePrefs},
    {"Layout: reset saved windows next launch", PCmd_ResetLayout},
    {"Hotkeys: enable keyboard shortcuts", PCmd_HotkeysOn},
};

void run_palette_action(int action, int& current_tab) {
    switch (action) {
        case PCmd_TabDashboard:
        case PCmd_TabProcessors:
        case PCmd_TabConnections:
        case PCmd_TabStrategy:
        case PCmd_TabOrdersAudit:
        case PCmd_TabBacktester:
        case PCmd_TabMlLab:
        case PCmd_TabWorkspace:
        case PCmd_TabOptions:
            current_tab = action - PCmd_TabDashboard;
            break;
        case PCmd_ViewOverview:
            g_ws_pending_view = WsView_Overview;
            current_tab = 7;
            break;
        case PCmd_ViewChart:
            g_ws_pending_view = WsView_Chart;
            current_tab = 7;
            break;
        case PCmd_ViewOrders:
            g_ws_pending_view = WsView_Orders;
            current_tab = 7;
            break;
        case PCmd_ViewDiscovery:
            g_ws_pending_view = WsView_Discovery;
            current_tab = 7;
            break;
        case PCmd_ViewLog:
            g_ws_pending_view = WsView_Log;
            current_tab = 7;
            break;
        case PCmd_ViewDebug:
            g_ws_pending_view = WsView_Debug;
            current_tab = 7;
            break;
        case PCmd_ViewFeed:
            g_ws_pending_view = WsView_Feed;
            current_tab = 7;
            break;
        case PCmd_ViewSettings:
            g_ws_pending_view = WsView_Settings;
            current_tab = 7;
            break;
        case PCmd_ViewSchedule:
            g_ws_pending_view = WsView_Schedule;
            current_tab = 7;
            break;
        case PCmd_ToggleHelp:
            g_help_open = !g_help_open;
            break;
        case PCmd_ToggleContrast:
            g_opts.high_contrast = !g_opts.high_contrast;
            g_ui_high_contrast = g_opts.high_contrast;
            apply_oled_theme();
            break;
        case PCmd_CycleFont:
            g_opts.font_scale =
                g_opts.font_scale == 100 ? 125
                : (g_opts.font_scale == 125 ? 150 : 100);
            g_font_scale_pending =
                static_cast<float>(g_opts.font_scale) / 100.0f;
            break;
        case PCmd_ToggleDensity:
            g_opts.compact_density = !g_opts.compact_density;
            g_ui_compact = g_opts.compact_density;
            apply_oled_theme();
            break;
        case PCmd_ToggleDetachChart:
            g_opts.detach_chart = !g_opts.detach_chart;
            break;
        case PCmd_ToggleDetachOrders:
            g_opts.detach_orders = !g_opts.detach_orders;
            break;
        case PCmd_ToggleSound:
            g_opts.sound_alerts = !g_opts.sound_alerts;
            g_sound_alerts = g_opts.sound_alerts;
            break;
        case PCmd_SavePrefs:
            save_ui_options();
            break;
        case PCmd_ResetLayout: {
            std::error_code ec;
            std::filesystem::remove(g_layout_ini_path, ec);
            g_prefs_status = ec ? "layout reset failed: " + ec.message()
                                : "layout file removed; restart to reset";
            break;
        }
        case PCmd_HotkeysOn:
            g_opts.hotkeys_enabled = true;
            g_prefs_status = "hotkeys enabled";
            break;
        default:
            break;
    }
}

void draw_command_palette(int& current_tab) {
    if (!g_cmd_palette_open) return;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        g_cmd_palette_open = false;
        return;
    }
    const ImVec2 work = ImGui::GetMainViewport()->WorkSize;
    ImGui::SetNextWindowSize(
        ImVec2((std::min)(620.0f * g_font_scale, work.x * 0.90f),
               (std::min)(520.0f * g_font_scale, work.y * 0.84f)),
        ImGuiCond_Appearing);
    const ImVec2 vp = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(vp, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowFocus();
    bool open = true;
    if (ImGui::Begin("Command palette - navigation only", &open,
                     ImGuiWindowFlags_NoSavedSettings)) {
        static char query[64] = {};
        static int selected = 0;
        static int matches[32] = {};
        static int match_n = 0;
        if (g_cmd_palette_focus) {
            g_cmd_palette_focus = false;
            query[0] = '\0';
            selected = 0;
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(-1.0f);
        const bool filter_changed =
            ImGui::InputTextWithHint("##cmdquery",
                                     "type a command (Ctrl+K, Esc)", query,
                                     sizeof(query));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("Trading controls are not in this palette; "
                            "START/STOP/FLATTEN live in Processors only.");
        ImGui::PopTextWrapPos();
        if (filter_changed) selected = 0;
        match_n = 0;
        for (const PaletteCmd& c : kPaletteCmds) {
            if (query[0] != '\0' && !contains_ci(c.label, query)) continue;
            if (match_n < 32) matches[match_n] = c.action;
            ++match_n;
        }
        const int shown = (std::min)(match_n, 12);
        if (shown <= 0) selected = 0;
        else if (selected >= shown) selected = shown - 1;
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) && shown > 0)
            selected = (selected + 1) % shown;
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) && shown > 0)
            selected = (selected + shown - 1) % shown;
        bool activate = false;
        int activated = -1;
        for (int i = 0; i < shown; ++i) {
            const auto it = std::find_if(
                std::begin(kPaletteCmds), std::end(kPaletteCmds),
                [&](const PaletteCmd& c) {
                    return c.action == matches[i];
                });
            if (it == std::end(kPaletteCmds)) continue;
            const bool is_sel = i == selected;
            if (ImGui::Selectable(it->label, is_sel)) {
                activate = true;
                activated = it->action;
            }
            if (is_sel) ImGui::SetItemDefaultFocus();
        }
        if (match_n > shown)
            ImGui::TextDisabled("... %d more; refine the query",
                                match_n - shown);
        if (ImGui::IsKeyPressed(ImGuiKey_Enter) && shown > 0) {
            activate = true;
            activated = matches[selected];
        }
        if (activate && activated >= 0) {
            g_cmd_palette_open = false;
            run_palette_action(activated, current_tab);
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::End();
    if (!open) g_cmd_palette_open = false;
}

void draw_help_window(const hft::UiMetaBlob& m, bool meta_fresh,
                      bool has_meta, bool live, bool observer,
                      bool can_control) {
    if (!g_help_open) return;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        g_help_open = false;
        return;
    }
    const ImVec2 work = ImGui::GetMainViewport()->WorkSize;
    ImGui::SetNextWindowSize(
        ImVec2((std::min)(760.0f * g_font_scale, work.x * 0.92f),
               (std::min)(620.0f * g_font_scale, work.y * 0.88f)),
        ImGuiCond_Appearing);
    const ImVec2 vp = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(vp, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowFocus();
    if (!ImGui::Begin("Help - operator quick start, glossary, hotkeys",
                      &g_help_open)) {
        ImGui::End();
        return;
    }
    if (!g_opts.onboarding_seen) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                           "FIRST-RUN CHECKLIST - reviewer only, no order "
                           "is sent");
    }
    const bool eng = has_meta;
    const bool feeds = meta_fresh && m.engine_count > 0 &&
                        feed_state_code(m.engines[0].fast, m.ts_ns,
                                        m.stale_ms) == 2 &&
                        feed_state_code(m.engines[0].slow, m.ts_ns,
                                         m.stale_ms) == 2;
    const bool profile = g_conn_prefs.mt5_profile_a[0] != '\0' ||
                         g_conn_prefs.ctrade_profile[0] != '\0';
    const bool reports = std::filesystem::is_regular_file(
        std::filesystem::path(bt_summary_path()));
    const auto line = [](bool ok, const char* text) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(
                               ok ? kColPositive : kColMutedFg),
                           "%s  %s", ok ? "[READY]" : "[WAIT ]", text);
        ImGui::PopTextWrapPos();
    };
    line(live, "Engine snapshot is live; title shows ENGINE LIVE.");
    line(eng, "META v1 present: Datafeed Analyse, guards and gate matrix.");
    line(feeds, "FAST and SLOW ticks are FRESH (not stale/never).");
    line(!observer && can_control,
         "This window owns the command ring; a second UI is OBSERVER.");
    line(profile, "Saved MT5/cTrade profile exists (passwords stay outside).");
    line(reports, "Backtester reports exist under LOCALAPPDATA state/reports.");
    if (!g_opts.onboarding_seen) {
        if (ImGui::Button("MARK CHECKLIST SEEN",
                          ImVec2(210.0f * g_font_scale,
                                 28.0f * g_font_scale))) {
            g_opts.onboarding_seen = true;
            save_ui_options();
            g_help_open = false;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("Checklist lines are live status, not a gate.");
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Operator path: Processors -> select engine -> "
                        "Pause/Resume -> START/STOP -> hold FLATTEN. "
                        "Workspace is read-only. F5/Ctrl+Shift+F act only "
                        "while Processors is the visible tab.");
    ImGui::PopTextWrapPos();

    ImGui::Separator();
    if (ImGui::BeginTabBar("help_tabs")) {
        if (ImGui::BeginTabItem("Glossary")) {
            if (ImGui::BeginTable("help_gloss", 2,
                                  ImGuiTableFlags_Borders |
                                      ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_ScrollY |
                                      ImGuiTableFlags_SizingStretchProp,
                                  ImVec2(0.0f,
                                         ImGui::GetContentRegionAvail().y))) {
                ImGui::TableSetupColumn("term",
                                         ImGuiTableColumnFlags_WidthFixed,
                                         170.0f * g_font_scale);
                ImGui::TableSetupColumn("meaning");
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableHeadersRow();
                const auto row = [&](const char* k, const char* v) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", k);
                    ImGui::TableNextColumn();
                    ImGui::TextWrapped("%s", v);
                };
                row("Px / point", "Engine fixed point: 1e-8 quote units. "
                    "The UI prints the integer directly, never a rounded "
                    "float.");
                row("Lots", "Engine micro-lots: 1.00 lot in the terminal is "
                    "100 engine units; 0.01 is 1.");
                row("FAST / SLOW", "The two providers of a spread engine. "
                    "BUY gap = fast bid - slow ask; SELL gap = slow bid - "
                    "fast ask, in points.");
                row("Execution / 2", "Entry fill and close fill latency "
                    "reported by the EA, milliseconds.");
                row("Slippage", "Adverse difference between requested and "
                    "filled price in points; 0 means at or better than "
                    "request.");
                row("P50 / P95", "Nearest-rank percentiles over the rows "
                    "currently shown (newest 256 confirmed closes).");
                row("toxic_pct", "S20 fast losers: losing closes under 1 s "
                    "divided by ALL closes. Fast losses raise it; slow "
                    "losses cannot.");
                row("FRESH / STALE", "Tick age versus the engine stale "
                    "limit. NEVER means no tick yet; STALE is not zero.");
                row("OneLeg", "Single-venue spread/momentum strategy.");
                row("TwoLeg", "Cross-broker hedge; one pair is two legs and "
                    "flatten is pair-expanded.");
                row("OneLegHidden", "Visible primary plus hidden hedge; "
                    "hedge released after the hidden delay.");
                row("MultiLeg", "Three or more venues, cheapest buy versus "
                    "richest sell.");
                row("PAUSE entries", "Global new-entry gate; exits and "
                    "protections keep running.");
                row("STOP processor", "Gates new entries for that engine; "
                    "it does not flatten.");
                row("FLATTEN", "Press-and-hold 0.8 s, armed for 5 s; sends "
                    "close intents, not a click-to-market.");
                row("OBSERVER", "Second hft_ui cannot command the same "
                    "namespace.");
                row("REPLAY", "Isolated HFT_UI_BRIDGE namespace; never the "
                    "live book.");
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Hotkeys")) {
            if (ImGui::BeginTable("help_keys", 2,
                                  ImGuiTableFlags_Borders |
                                      ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_ScrollY |
                                      ImGuiTableFlags_SizingStretchProp,
                                  ImVec2(0.0f,
                                         ImGui::GetContentRegionAvail().y))) {
                ImGui::TableSetupColumn("key");
                ImGui::TableSetupColumn("action");
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableHeadersRow();
                const auto krow = [&](const char* k, const char* v) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(k);
                    ImGui::TableNextColumn();
                    ImGui::TextWrapped("%s", v);
                };
                krow("Ctrl+K", "Open/close this command palette (navigation "
                     "and UI toggles; no orders).");
                krow("F1", "Open/close help, glossary and first-run checklist.");
                krow("F5", "Processors only: START/STOP the selected engine. "
                     "Ignored while a text field is active.");
                krow("Ctrl+Shift+F", "Processors only: arm FLATTEN ALL for 5 s. "
                     "It still needs the visible press-and-hold confirmation.");
                krow("Esc", "Cancel any armed flatten and close the palette or "
                     "help window.");
                krow("Tab/arrows", "Keyboard focus always draws the yellow ring "
                     "(high contrast) or white ring.");
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

bool read_whole_file(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in),
               std::istreambuf_iterator<char>());
    return in.good() || in.eof();
}

double json_num_field(const std::string& text, const char* key) {
    const std::string pat = std::string("\"") + key + "\"";
    std::size_t at = text.find(pat);
    if (at == std::string::npos) return 0.0;
    at = text.find(':', at + pat.size());
    if (at == std::string::npos) return 0.0;
    const char* begin = text.c_str() + at + 1;
    char* end = nullptr;
    const double vats = std::strtod(begin, &end);
    if (end == begin || !std::isfinite(vats)) return 0.0;
    return vats;
}

std::string bt_report_dir() { return bt_work_dir() + "\\state\\reports"; }
std::string bt_summary_path() {
    return bt_report_dir() + "\\backtest_summary.json";
}
std::string bt_trades_path() { return bt_report_dir() + "\\backtest_trades.csv"; }
std::string bt_baseline_path() {
    return ui_state_dir() + "\\backtest_baseline.json";
}

void bt_parse_summary_file(const std::string& path, BtReport& rep) {
    std::string text;
    if (!read_whole_file(path, text)) return;
    if (text.find("\"net_pnl\"") == std::string::npos) return;
    rep.summary_ok = true;
    rep.ticks = json_num_field(text, "ticks");
    rep.bad_ticks = json_num_field(text, "bad_ticks");
    rep.trades_n = json_num_field(text, "trades");
    rep.pairs = json_num_field(text, "pairs");
    rep.wins = json_num_field(text, "wins");
    rep.win_rate = json_num_field(text, "win_rate_pct");
    rep.gross = json_num_field(text, "gross_pnl");
    rep.fees = json_num_field(text, "fees");
    rep.net = json_num_field(text, "net_pnl");
    rep.max_dd = json_num_field(text, "max_drawdown");
    rep.sharpe = json_num_field(text, "sharpe_per_trade");
    rep.avg_points = json_num_field(text, "avg_points");
    rep.open_positions = json_num_field(text, "open_positions");
    rep.pending_entries = json_num_field(text, "pending_entries");
    rep.seed = json_num_field(text, "seed");
    rep.latency_ms = json_num_field(text, "latency_ms");
    rep.close_latency_ms = json_num_field(text, "close_latency_ms");
    rep.slippage = json_num_field(text, "slippage_points");
    rep.max_slippage = json_num_field(text, "max_slippage_points");
    rep.zero_slip = json_num_field(text, "zero_slip_pct");
    rep.fee_per_lot = json_num_field(text, "fee_per_lot");
    rep.commission = json_num_field(text, "commission_per_lot");
    rep.orphan_ms = json_num_field(text, "orphan_timeout_ms");
}

bool bt_load_report(BtReport& rep) {
    rep = BtReport{};
    bt_parse_summary_file(bt_summary_path(), rep);
    std::ifstream in(bt_trades_path());
    if (in) {
        std::string line;
        if (std::getline(in, line)) {
            while (std::getline(in, line) &&
                   rep.trades.size() < 20000) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                const auto c = parse_csv_line(line);
                if (c.size() < 15) continue;
                BtTradeRow r{};
                r.entry_ns = static_cast<std::uint64_t>(
                    std::strtoll(c[0].c_str(), nullptr, 10));
                r.exit_ns = static_cast<std::uint64_t>(
                    std::strtoll(c[1].c_str(), nullptr, 10));
                r.symbol = c[2];
                r.side = c[3];
                r.lots = std::strtoll(c[4].c_str(), nullptr, 10);
                r.entry_px = std::strtoll(c[5].c_str(), nullptr, 10);
                r.exit_px = std::strtoll(c[6].c_str(), nullptr, 10);
                r.points = std::strtoll(c[7].c_str(), nullptr, 10);
                r.pnl = std::strtod(c[8].c_str(), nullptr);
                r.fees = std::strtod(c[9].c_str(), nullptr);
                r.net = std::strtod(c[10].c_str(), nullptr);
                r.venue = std::strtoll(c[11].c_str(), nullptr, 10);
                r.engine = c[12];
                r.leg = c[13];
                r.reason = c[14];
                rep.trades.push_back(std::move(r));
            }
            rep.trades_ok = !rep.trades.empty();
            if (!rep.trades.empty()) {
                std::vector<std::pair<std::uint64_t, std::size_t>> order;
                order.reserve(rep.trades.size());
                for (std::size_t i = 0; i < rep.trades.size(); ++i)
                    order.emplace_back(rep.trades[i].exit_ns, i);
                std::sort(order.begin(), order.end());
                rep.equity.reserve(order.size());
                double cumulative = 0.0;
                double peak = 0.0;
                for (const auto& entry : order) {
                    cumulative += rep.trades[entry.second].net;
                    if (cumulative > peak) peak = cumulative;
                    const double dd = peak - cumulative;
                    if (dd > rep.equity_max_dd) rep.equity_max_dd = dd;
                    rep.equity.push_back(cumulative);
                }
            }
        }
    }
    g_bt_load_status = rep.summary_ok
        ? "summary loaded: " + bt_summary_path()
        : "summary missing: " + bt_summary_path();
    if (rep.trades_ok)
        g_bt_load_status += "  |  " + std::to_string(rep.trades.size()) +
                            " trade rows";
    return rep.summary_ok || rep.trades_ok;
}

void bt_scan_traces() {
    g_bt_trace_n = 0;
    g_bt_trace_status.clear();
    const std::string dir = trim_ws(g_opts.trace_dir);
    std::error_code ec;
    if (dir.empty() || !std::filesystem::is_directory(dir, ec)) {
        g_bt_trace_status = "trace dir not found: " + dir;
        return;
    }
    std::vector<std::string> found;
    for (std::filesystem::directory_iterator it(dir, ec), end;
         it != end && !ec && found.size() < 64; ++it) {
        if (!it->is_regular_file(ec)) continue;
        const std::string leaf = it->path().filename().string();
        const std::string ext = it->path().extension().string();
        if (ext == ".ticks" || ext == ".tfx" || ext == ".TFX")
            found.push_back(it->path().string());
        (void)leaf;
    }
    std::sort(found.begin(), found.end());
    for (const auto& p : found) {
        if (g_bt_trace_n >= static_cast<int>(g_bt_traces.size())) break;
        g_bt_traces[g_bt_trace_n] = p;
        g_bt_trace_pick[g_bt_trace_n] = false;
        ++g_bt_trace_n;
    }
    g_bt_trace_status =
        "found " + std::to_string(g_bt_trace_n) + " trace input(s) in " + dir;
}

std::string bt_number(double v) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.6f", v);
    return buf;
}

std::string bt_command_ticks() {
    std::string combined = trim_ws(g_opts.bt_ticks);
    for (int i = 0; i < g_bt_trace_n; ++i) {
        if (!g_bt_trace_pick[i]) continue;
        if (!combined.empty()) combined += ';';
        combined += g_bt_traces[i];
    }
    return combined;
}

bool bt_order_matches(const BtTradeRow& r) {
    if (g_bt_filter[0] == '\0') return true;
    return contains_ci(r.symbol.c_str(), g_bt_filter) ||
           contains_ci(r.side.c_str(), g_bt_filter) ||
           contains_ci(r.engine.c_str(), g_bt_filter) ||
           contains_ci(r.leg.c_str(), g_bt_filter) ||
           contains_ci(r.reason.c_str(), g_bt_filter);
}

std::string bt_make_baseline() {
    if (!g_bt_cur.summary_ok)
        return "baseline not saved: load a completed report first";
    std::error_code ec;
    std::filesystem::copy_file(
        bt_summary_path(), bt_baseline_path(),
        std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) return "baseline failed: " + ec.message();
    g_bt_base = BtReport{};
    bt_parse_summary_file(bt_baseline_path(), g_bt_base);
    return "baseline saved -> " + bt_baseline_path();
}

void draw_bt_orders(const BtReport& rep) {
    ImGui::SetNextItemWidth(220);
    ImGui::InputTextWithHint("##bt_filter", "filter symbol / side / leg / reason",
                             g_bt_filter, IM_ARRAYSIZE(g_bt_filter));
    ImGui::SameLine();
    if (ImGui::Button("Clear", ImVec2(70, 24))) g_bt_filter[0] = '\0';
    ImGui::SameLine(0.0f, 18.0f);
    if (ImGui::Button("EXPORT ORDERS CSV", ImVec2(170, 24))) {
        SYSTEMTIME sys{};
        GetSystemTime(&sys);
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                      sys.wYear, sys.wMonth, sys.wDay, sys.wHour,
                      sys.wMinute, sys.wSecond);
        const std::string path =
            ui_state_dir() + "\\backtest_orders_" + stamp + ".csv";
        std::ofstream out(path, std::ios::trunc);
        std::uint32_t written = 0;
        if (out) {
            out << "entry_ts,exit_ts,symbol,side,lots,entry_px,exit_px,"
                   "points,pnl,fees,net,venue,engine,leg,reason\n";
            for (const BtTradeRow& r : rep.trades) {
                if (!bt_order_matches(r)) continue;
                out << r.entry_ns << ',' << r.exit_ns << ','
                    << r.symbol << ',' << r.side << ',' << r.lots << ','
                    << r.entry_px << ',' << r.exit_px << ',' << r.points
                    << ',' << r.pnl << ',' << r.fees << ',' << r.net
                    << ',' << r.venue << ',' << r.engine << ',' << r.leg
                    << ',' << r.reason << '\n';
                ++written;
            }
            g_bt_export_status = out
                ? "saved " + std::to_string(written) + " rows -> " + path
                : "write failed: " + path;
        } else {
            g_bt_export_status = "cannot open " + path;
        }
    }
    if (!g_bt_export_status.empty()) ImGui::TextDisabled("%s", g_bt_export_status.c_str());

    if (ImGui::BeginTable("bt_orders_tbl", 14,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_ScrollX |
                              ImGuiTableFlags_SizingFixedFit,
                          ImVec2(0, 235))) {
        ImGui::TableSetupColumn("exit utc",
                                 ImGuiTableColumnFlags_WidthFixed, 96.0f);
        ImGui::TableSetupColumn("symbol", ImGuiTableColumnFlags_WidthFixed, 88.0f);
        ImGui::TableSetupColumn("side", ImGuiTableColumnFlags_WidthFixed, 44.0f);
        ImGui::TableSetupColumn("lots", ImGuiTableColumnFlags_WidthFixed, 58.0f);
        ImGui::TableSetupColumn("entry", ImGuiTableColumnFlags_WidthFixed, 84.0f);
        ImGui::TableSetupColumn("exit", ImGuiTableColumnFlags_WidthFixed, 84.0f);
        ImGui::TableSetupColumn("pts", ImGuiTableColumnFlags_WidthFixed, 56.0f);
        ImGui::TableSetupColumn("pnl", ImGuiTableColumnFlags_WidthFixed, 66.0f);
        ImGui::TableSetupColumn("fees", ImGuiTableColumnFlags_WidthFixed, 60.0f);
        ImGui::TableSetupColumn("net", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("venue", ImGuiTableColumnFlags_WidthFixed, 50.0f);
        ImGui::TableSetupColumn("engine", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("leg", ImGuiTableColumnFlags_WidthFixed, 50.0f);
        ImGui::TableSetupColumn("reason",
                                 ImGuiTableColumnFlags_WidthFixed, 92.0f);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        // Cache the filtered row indices (reversed newest-first) so the
        // per-frame cost is O(visible rows), not O(all trades). Rebuild only
        // when the report identity or the filter text changes.
        static std::vector<int> s_bt_idx;
        static std::size_t s_bt_src_size = static_cast<std::size_t>(-1);
        static const void* s_bt_src = nullptr;
        static std::string s_bt_filter_sig;
        const std::string filter_sig(g_bt_filter);
        if (s_bt_src != static_cast<const void*>(&rep) ||
            s_bt_src_size != rep.trades.size() ||
            s_bt_filter_sig != filter_sig) {
            s_bt_src = &rep;
            s_bt_src_size = rep.trades.size();
            s_bt_filter_sig = filter_sig;
            s_bt_idx.clear();
            s_bt_idx.reserve(rep.trades.size());
            for (int i = static_cast<int>(rep.trades.size()) - 1; i >= 0; --i)
                if (bt_order_matches(rep.trades[i])) s_bt_idx.push_back(i);
        }
        const std::uint32_t shown =
            static_cast<std::uint32_t>(s_bt_idx.size());
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(s_bt_idx.size()));
        while (clip.Step()) {
            for (int vi = clip.DisplayStart; vi < clip.DisplayEnd; ++vi) {
                const BtTradeRow& r = rep.trades[s_bt_idx[vi]];
                ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char ts[16];
            format_utc_short(r.exit_ns, ts, sizeof(ts));
            ImGui::TextDisabled("%s", ts);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.symbol.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.side.c_str());
            ImGui::TableNextColumn();
            char lots[32];
            std::snprintf(lots, sizeof(lots), "%lld.%02lld",
                          static_cast<long long>(r.lots / 100),
                          static_cast<long long>(std::llabs(r.lots % 100)));
            right_text("%s", lots);
            ImGui::TableNextColumn();
            char epx[32], xpx[32];
            std::snprintf(epx, sizeof(epx), "%lld.%05lld",
                          static_cast<long long>(r.entry_px / 1000),
                          static_cast<long long>(
                              std::llabs(r.entry_px % 1000)));
            std::snprintf(xpx, sizeof(xpx), "%lld.%05lld",
                          static_cast<long long>(r.exit_px / 1000),
                          static_cast<long long>(
                              std::llabs(r.exit_px % 1000)));
            right_text("%s", epx);
            ImGui::TableNextColumn();
            right_text("%s", xpx);
            ImGui::TableNextColumn();
            right_text("%lld", static_cast<long long>(r.points));
            ImGui::TableNextColumn();
            right_text("%+.2f", r.pnl);
            ImGui::TableNextColumn();
            right_text("%.2f", r.fees);
            ImGui::TableNextColumn();
            right_text("%+.2f", r.net);
            ImGui::TableNextColumn();
            right_text("%lld", static_cast<long long>(r.venue));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.engine.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.leg.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.reason.c_str());
            }
        }
        if (shown == 0) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled(rep.trades.empty()
                                    ? "No trade rows in the report."
                                    : "Filter matched no rows.");
        }
        ImGui::EndTable();
    }
}

void draw_bt_equity(const BtReport& rep) {
    if (rep.equity.size() < 2) {
        ImGui::TextDisabled("Equity curve needs at least two closed legs.");
        return;
    }
    double min_v = rep.equity[0];
    double max_v = rep.equity[0];
    for (const double v : rep.equity) {
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
    }
    if (min_v > 0.0) min_v = 0.0;
    if (max_v < 0.0) max_v = 0.0;
    const double span = (std::max)(1.0e-9, max_v - min_v);
    char info[192];
    std::snprintf(info, sizeof(info),
                  "closed legs %zu   final net %+.2f   peak %+.2f   "
                  "curve max DD %.2f",
                  rep.equity.size(), rep.equity.back(), max_v,
                  rep.equity_max_dd);
    // Fase 7: the summary line is the headline KPI -> larger mono font.
    if (g_font_kpi != nullptr) ImGui::PushFont(g_font_kpi);
    ImGui::TextDisabled("%s", info);
    if (g_font_kpi != nullptr) ImGui::PopFont();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = 230.0f;
    const float lx = p.x + 74.0f;
    const float rx = p.x + width - 12.0f;
    const float ty = p.y + 8.0f;
    const float by = p.y + height - 8.0f;
    dl->AddRectFilled(ImVec2(p.x, p.y),
                      ImVec2(p.x + width, p.y + height), kColCard, 4.0f);
    dl->AddRect(ImVec2(p.x, p.y), ImVec2(p.x + width, p.y + height),
                kColBorder, 4.0f);
    const auto yof = [&](double v) {
        return by - static_cast<float>(
            (v - min_v) / span) * (by - ty);
    };
    const float zero_y = yof(0.0);
    dl->AddLine(ImVec2(lx, zero_y), ImVec2(rx, zero_y), kColBorder, 1.0f);
    const std::size_t n = rep.equity.size();
    // Min/max decimation per pixel column (like the latency chart): each column
    // records BOTH the min and max of the values that fall in it, so peaks and
    // troughs (drawdowns) are never skipped by stride sampling. O(n) once per
    // frame, bounded by the chart width (<= ~1600 columns).
    const int cols = static_cast<int>((rx - lx) > 8.0f ? (rx - lx) : 8.0f);
    if (cols > 0 && n > 0) {
        std::vector<float> cmin(static_cast<std::size_t>(cols), 0.0f);
        std::vector<float> cmax(static_cast<std::size_t>(cols), 0.0f);
        std::vector<bool> cset(static_cast<std::size_t>(cols), false);
        for (std::size_t k = 0; k < n; ++k) {
            int ci = static_cast<int>(
                (static_cast<double>(k) /
                 static_cast<double>((std::max<std::size_t>)(1, n - 1))) *
                (cols - 1));
            if (ci < 0) ci = 0;
            if (ci >= cols) ci = cols - 1;
            const float y = yof(rep.equity[k]);
            if (!cset[ci]) {
                cmin[ci] = y;
                cmax[ci] = y;
                cset[ci] = true;
            } else {
                if (y < cmin[ci]) cmin[ci] = y;
                if (y > cmax[ci]) cmax[ci] = y;
            }
        }
        // Draw a vertical segment per column from its min to max (captures the
        // envelope), then connect column-to-column so the trend line is intact.
        ImVec2 prior{};
        float prior_x = 0.0f;
        bool have_prior = false;
        for (int ci = 0; ci < cols; ++ci) {
            if (!cset[ci]) continue;
            const float x = lx + static_cast<float>(ci);
            dl->AddLine(ImVec2(x, cmin[ci]), ImVec2(x, cmax[ci]), kColInfo,
                        1.0f);
            if (have_prior)
                dl->AddLine(ImVec2(prior_x, prior.y), ImVec2(x, cmax[ci]),
                            kColInfo, 1.0f);
            prior = ImVec2(x, cmax[ci]);
            prior_x = x;
            have_prior = true;
        }
        // Ensure the true last point is represented.
        if (n > 0) {
            const float x = rx;
            const ImVec2 cur(x, yof(rep.equity[n - 1]));
            if (have_prior)
                dl->AddLine(ImVec2(prior_x, prior.y), cur, kColInfo, 1.3f);
        }
    }
    char top[32], bot[32];
    std::snprintf(top, sizeof(top), "%+.1f", max_v);
    std::snprintf(bot, sizeof(bot), "%+.1f", min_v);
    dl->AddText(ImVec2(p.x + 4.0f, ty), kColMutedFg, top);
    dl->AddText(ImVec2(p.x + 4.0f, by - 14.0f), kColMutedFg, bot);
    dl->AddText(ImVec2(lx, by + 4.0f), kColMutedFg, "oldest -> newest");
    ImGui::Dummy(ImVec2(width, height));
    if (rep.max_dd > 0.0) {
        char warn[128];
        std::snprintf(warn, sizeof(warn),
                      "Report max drawdown %.2f (summary field).",
                      rep.max_dd);
        ImGui::TextDisabled("%s", warn);
    }
}

void draw_bt_gap(const BtReport& rep) {
    if (rep.trades.empty()) {
        ImGui::TextDisabled("No closed legs in the report.");
        return;
    }
    static const char* kLabel[11] = {
        "< -20", "-20..-10", "-10..-5", "-5..-2", "-2..0",
        "0", "0..2", "2..5", "5..10", "10..20", "> 20"};
    std::uint32_t count[11]{};
    std::uint32_t wins[11]{};
    double net_sum[11]{};
    long long pts_sum[11]{};
    long long pts_total = 0;
    double net_total = 0.0;
    for (const BtTradeRow& r : rep.trades) {
        const long long p = r.points;
        const int b = p < -20 ? 0 : p < -10 ? 1 : p < -5 ? 2
                      : p < -2 ? 3 : p < 0 ? 4 : p == 0 ? 5
                      : p < 2 ? 6 : p < 5 ? 7 : p < 10 ? 8
                      : p < 20 ? 9 : 10;
        ++count[b];
        if (r.net > 0.0) ++wins[b];
        net_sum[b] += r.net;
        pts_sum[b] += p;
        pts_total += p;
        net_total += r.net;
    }
    const std::size_t n = rep.trades.size();
    char head[192];
    std::snprintf(head, sizeof(head),
                  "legs %zu   points sum %+lld   net sum %+.2f   "
                  "avg points %+.2f",
                  n, pts_total, net_total,
                  static_cast<double>(pts_total) /
                      static_cast<double>(n));
    ImGui::TextDisabled("%s", head);
    ImGui::TextDisabled("Gap view is realized leg points from the report, "
                        "not a quote-to-quote spread series.");
    if (ImGui::BeginTable("bt_gap_tbl", 5,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("points bucket");
        ImGui::TableSetupColumn("legs");
        ImGui::TableSetupColumn("share");
        ImGui::TableSetupColumn("sum points");
        ImGui::TableSetupColumn("avg net");
        ImGui::TableHeadersRow();
        for (int i = 0; i < 11; ++i) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(kLabel[i]);
            ImGui::TableNextColumn();
            right_text("%u", count[i]);
            ImGui::TableNextColumn();
            right_text("%.1f%%", n ? 100.0 * count[i] / n : 0.0);
            ImGui::TableNextColumn();
            right_text("%+lld", pts_sum[i]);
            ImGui::TableNextColumn();
            right_text("%+.2f", count[i] ? net_sum[i] / count[i] : 0.0);
        }
        ImGui::EndTable();
    }
}

void draw_bt_compare(const BtReport& cur, const BtReport& base) {
    if (!base.summary_ok) {
        ImGui::TextDisabled("No baseline yet. Press SET CURRENT AS BASELINE "
                            "after a run.");
        return;
    }
    const auto numrow = [&](const char* key, double c, double b) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", key);
        ImGui::TableNextColumn();
        right_text("%.6g", c);
        ImGui::TableNextColumn();
        right_text("%.6g", b);
        ImGui::TableNextColumn();
        right_text("%+.6g", c - b);
    };
    section_label("AGGREGATE");
    if (ImGui::BeginTable("bt_cmp_agg", 4,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("metric");
        ImGui::TableSetupColumn("current");
        ImGui::TableSetupColumn("baseline");
        ImGui::TableSetupColumn("delta");
        ImGui::TableHeadersRow();
        numrow("ticks", cur.ticks, base.ticks);
        numrow("bad ticks", cur.bad_ticks, base.bad_ticks);
        numrow("trades", cur.trades_n, base.trades_n);
        numrow("pairs", cur.pairs, base.pairs);
        numrow("wins", cur.wins, base.wins);
        numrow("win rate %", cur.win_rate, base.win_rate);
        numrow("gross", cur.gross, base.gross);
        numrow("fees", cur.fees, base.fees);
        numrow("net", cur.net, base.net);
        numrow("max drawdown", cur.max_dd, base.max_dd);
        numrow("sharpe", cur.sharpe, base.sharpe);
        numrow("avg points", cur.avg_points, base.avg_points);
        numrow("open positions", cur.open_positions, base.open_positions);
        numrow("pending entries", cur.pending_entries, base.pending_entries);
        ImGui::EndTable();
    }
    section_label("EXECUTION MODEL (config + overrides)");
    if (ImGui::BeginTable("bt_cmp_model", 4,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("metric");
        ImGui::TableSetupColumn("current");
        ImGui::TableSetupColumn("baseline");
        ImGui::TableSetupColumn("delta");
        ImGui::TableHeadersRow();
        numrow("open latency ms", cur.latency_ms, base.latency_ms);
        numrow("close latency ms", cur.close_latency_ms, base.close_latency_ms);
        numrow("slip base pts", cur.slippage, base.slippage);
        numrow("slip max pts", cur.max_slippage, base.max_slippage);
        numrow("zero slip %", cur.zero_slip, base.zero_slip);
        numrow("fee per lot", cur.fee_per_lot, base.fee_per_lot);
        numrow("commission per lot", cur.commission, base.commission);
        numrow("orphan timeout ms", cur.orphan_ms, base.orphan_ms);
        numrow("seed", cur.seed, base.seed);
        ImGui::EndTable();
    }
    char verdict[192];
    std::snprintf(verdict, sizeof(verdict),
                  "net delta %+.2f  |  trade delta %+.0f  |  "
                  "win-rate delta %+.2f pp",
                  cur.net - base.net,
                  cur.trades_n - base.trades_n,
                  cur.win_rate - base.win_rate);
    ImGui::TextDisabled("%s", verdict);
    if (ImGui::Button("EXPORT COMPARE CSV", ImVec2(170, 24))) {
        SYSTEMTIME sys{};
        GetSystemTime(&sys);
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "%04d%02d%02d_%02d%02d%02d",
                      sys.wYear, sys.wMonth, sys.wDay, sys.wHour,
                      sys.wMinute, sys.wSecond);
        const std::string path =
            ui_state_dir() + "\\backtest_compare_" + stamp + ".csv";
        std::ofstream out(path, std::ios::trunc);
        if (!out) {
            g_bt_cmp_status = "CSV not saved: cannot open " + path;
        } else {
            out << "metric,current,baseline,delta\n";
            out << "ticks," << cur.ticks << ',' << base.ticks << ','
                << cur.ticks - base.ticks << "\n";
            out << "trades," << cur.trades_n << ',' << base.trades_n << ','
                << cur.trades_n - base.trades_n << "\n";
            out << "pairs," << cur.pairs << ',' << base.pairs << ','
                << cur.pairs - base.pairs << "\n";
            out << "wins," << cur.wins << ',' << base.wins << ','
                << cur.wins - base.wins << "\n";
            out << "win_rate_pct," << cur.win_rate << ',' << base.win_rate
                << ',' << cur.win_rate - base.win_rate << "\n";
            out << "gross_pnl," << cur.gross << ',' << base.gross << ','
                << cur.gross - base.gross << "\n";
            out << "fees," << cur.fees << ',' << base.fees << ','
                << cur.fees - base.fees << "\n";
            out << "net_pnl," << cur.net << ',' << base.net << ','
                << cur.net - base.net << "\n";
            out << "max_drawdown," << cur.max_dd << ',' << base.max_dd
                << ',' << cur.max_dd - base.max_dd << "\n";
            out << "sharpe_per_trade," << cur.sharpe << ',' << base.sharpe
                << ',' << cur.sharpe - base.sharpe << "\n";
            out << "avg_points," << cur.avg_points << ',' << base.avg_points
                << ',' << cur.avg_points - base.avg_points << "\n";
            out << "open_latency_ms," << cur.latency_ms << ','
                << base.latency_ms << ',' << cur.latency_ms - base.latency_ms
                << "\n";
            out << "close_latency_ms," << cur.close_latency_ms << ','
                << base.close_latency_ms << ','
                << cur.close_latency_ms - base.close_latency_ms << "\n";
            out << "max_slippage_points," << cur.max_slippage << ','
                << base.max_slippage << ','
                << cur.max_slippage - base.max_slippage << "\n";
            out << "zero_slip_pct," << cur.zero_slip << ','
                << base.zero_slip << ',' << cur.zero_slip - base.zero_slip
                << "\n";
            g_bt_cmp_status = out ? "saved -> " + path
                                  : "write failed: " + path;
        }
    }
    if (!g_bt_cmp_status.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", g_bt_cmp_status.c_str());
    }
}

void draw_bt_results() {
    static bool was_running = false;
    if (!g_bt_baseline_tried) {
        g_bt_baseline_tried = true;
        bt_parse_summary_file(bt_baseline_path(), g_bt_base);
    }

    ImGui::Spacing();
    section_label("RESULTS - state/reports");
    if (ImGui::Button("LOAD RESULTS", ImVec2(120, 26))) {
        BtReport loaded;
        if (bt_load_report(loaded)) g_bt_cur = std::move(loaded);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!g_bt_cur.summary_ok);
    if (ImGui::Button("SET AS BASELINE", ImVec2(140, 26)))
        g_bt_cmp_status = bt_make_baseline();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("CLEAR BASELINE", ImVec2(130, 26))) {
        std::error_code ec;
        std::filesystem::remove(bt_baseline_path(), ec);
        g_bt_base = BtReport{};
        g_bt_cmp_status = ec ? "clear failed: " + ec.message()
                            : "baseline cleared";
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", g_bt_load_status.empty()
                              ? "no report loaded"
                              : g_bt_load_status.c_str());
    if (!g_bt_cmp_status.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", g_bt_cmp_status.c_str());
    }

    if (was_running && !g_bt.running && g_bt.exit_code == 0) {
        BtReport loaded;
        if (bt_load_report(loaded)) g_bt_cur = std::move(loaded);
    }
    was_running = g_bt.running;

    if (!g_bt_cur.summary_ok && !g_bt_cur.trades_ok) {
        ImGui::TextDisabled("No reports loaded. Run once, then LOAD RESULTS "
                            "or let exit 0 reload them automatically.");
        return;
    }

    if (!g_bt_cur.summary_ok) {
        ImGui::TextColored(
            ImGui::ColorConvertU32ToFloat4(kColWarnFg),
            "summary JSON missing - KPI panel is marked unavailable, not "
            "zero. Trade rows below come from backtest_trades.csv.");
    }
    char a[48], b[48], c[48];
    const auto row3 = [&](const char* k1, const char* v1, const char* k2,
                          const char* v2, const char* k3, const char* v3) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", k1);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(v1);
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", k2);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(v2);
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", k3);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(v3);
    };
    if (g_bt_cur.summary_ok &&
        ImGui::BeginTable("bt_kpi", 6, ImGuiTableFlags_Borders |
                                          ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_SizingStretchProp)) {
        std::snprintf(a, sizeof(a), "%.0f", g_bt_cur.ticks);
        std::snprintf(b, sizeof(b), "%.0f", g_bt_cur.trades_n);
        std::snprintf(c, sizeof(c), "%.0f", g_bt_cur.pairs);
        row3("ticks", a, "trades", b, "pairs", c);
        std::snprintf(a, sizeof(a), "%.0f", g_bt_cur.wins);
        std::snprintf(b, sizeof(b), "%.2f%%", g_bt_cur.win_rate);
        std::snprintf(c, sizeof(c), "%.0f", g_bt_cur.bad_ticks);
        row3("wins", a, "win rate", b, "bad ticks", c);
        std::snprintf(a, sizeof(a), "%+.2f", g_bt_cur.gross);
        std::snprintf(b, sizeof(b), "%.2f", g_bt_cur.fees);
        std::snprintf(c, sizeof(c), "%+.2f", g_bt_cur.net);
        row3("gross", a, "fees", b, "net", c);
        std::snprintf(a, sizeof(a), "%.2f", g_bt_cur.max_dd);
        std::snprintf(b, sizeof(b), "%.2f", g_bt_cur.sharpe);
        std::snprintf(c, sizeof(c), "%+.2f", g_bt_cur.avg_points);
        row3("max DD", a, "sharpe", b, "avg points", c);
        std::snprintf(a, sizeof(a), "%.0f", g_bt_cur.open_positions);
        std::snprintf(b, sizeof(b), "%.0f", g_bt_cur.pending_entries);
        std::snprintf(c, sizeof(c), "%.0f", g_bt_cur.seed);
        row3("open", a, "pending", b, "seed", c);
        std::snprintf(a, sizeof(a), "%.1f", g_bt_cur.latency_ms);
        std::snprintf(b, sizeof(b), "%.1f", g_bt_cur.close_latency_ms);
        std::snprintf(c, sizeof(c), "%.1f", g_bt_cur.max_slippage);
        row3("open ms", a, "close ms", b, "max slip", c);
        std::snprintf(a, sizeof(a), "%.2f", g_bt_cur.zero_slip);
        std::snprintf(b, sizeof(b), "%.4f", g_bt_cur.fee_per_lot);
        std::snprintf(c, sizeof(c), "%.4f", g_bt_cur.commission);
        row3("zero slip %", a, "fee/lot", b, "comm/lot", c);
        ImGui::EndTable();
    }

    if (ImGui::BeginTabBar("bt_result_views")) {
        if (ImGui::BeginTabItem("Orders")) {
            draw_bt_orders(g_bt_cur);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Equity")) {
            draw_bt_equity(g_bt_cur);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Gap")) {
            draw_bt_gap(g_bt_cur);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Compare")) {
            draw_bt_compare(g_bt_cur, g_bt_base);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

// ---- ML Lab tab -----------------------------------------------------------
// Orchestrates the offline trainer + evaluation. Training is a sibling process
// (see ml_lab_start); this tab only edits inputs, shows status/log and lets the
// operator send a trained model to the Backtester for validation. It never
// writes engine config and never touches the live bridge.
void draw_ml_lab_tab(const hft::UiSnapshot& s, hft::Nanos ui_now) {
    (void)s; (void)ui_now;
    ml_lab_poll();

    ImGui::TextUnformatted("ML Lab");
    ImGui::SameLine();
    ImGui::TextDisabled("- offline train / evaluate; never touches the live "
                        "engine");
    ImGui::Spacing();

    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                           ImGui::GetContentRegionAvail().x);
    ImGui::TextDisabled(
        "Cross-venue GATE workflow: two venue CSVs -> Align (pair CSV) -> "
        "Train pair model -> attach as <SYM>.ml_gate_model (config-only). "
        "Runs offline; never modifies engine config.");
    ImGui::PopTextWrapPos();

    // Model status for the chosen symbol (read-only truth from disk).
    const std::string sym = trim_ws(g_ml_lab.symbol);
    const std::string out_rel = trim_ws(g_ml_lab.out_model);
    bool artefact_exists = false;
    std::uintmax_t artefact_sz = 0;
    {
        std::error_code ec;
        const std::string abs = ml_repo_path(out_rel);
        artefact_exists = std::filesystem::is_regular_file(abs, ec);
        if (artefact_exists) artefact_sz = std::filesystem::file_size(abs, ec);
    }

    if (ImGui::BeginTabBar("ml_lab_sections")) {
        if (ImGui::BeginTabItem("Train")) {
            section_label("1. VENUES (export CSVs with MqlTickExport.mq5)");
            ImGui::SetNextItemWidth(220);
            ImGui::InputText("Symbol", g_ml_lab.symbol,
                             sizeof(g_ml_lab.symbol));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(200);
            ImGui::InputText("Point", g_ml_lab.point, sizeof(g_ml_lab.point));
            ImGui::SameLine();
            ImGui::TextDisabled("(EURUSD 0.00001, XAUUSD 0.01, USDJPY 0.001)");
            ImGui::SetNextItemWidth(420);
            ImGui::InputText("Venue A (fast/brokerA) CSV", g_ml_lab.csv_a,
                             sizeof(g_ml_lab.csv_a));
            ImGui::SetNextItemWidth(420);
            ImGui::InputText("Venue B (slow/brokerB) CSV", g_ml_lab.csv_b,
                             sizeof(g_ml_lab.csv_b));
            ImGui::SetNextItemWidth(420);
            ImGui::InputText("Aligned pair CSV (output)", g_ml_lab.pair_csv,
                             sizeof(g_ml_lab.pair_csv));

            ImGui::BeginDisabled(g_ml_lab.running);
            if (ImGui::Button("ALIGN pair", ImVec2(140, 24)))
                ml_lab_align();
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Validate pair CSV", ImVec2(160, 24)))
                ml_lab_validate_dataset();
            ImGui::SameLine();
            ImGui::TextDisabled("align_streams.py finds the time offset by "
                                "price agreement, then merges");
            if (!g_ml_lab.dataset_report.empty()) {
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(
                        g_ml_lab.dataset_ok ? kColPositive : kColWarnFg),
                    "%s", g_ml_lab.dataset_report.c_str());
            }

            section_label("2. TRAIN (gap-convergence label, net-of-cost)");
            ImGui::SetNextItemWidth(120);
            ImGui::InputInt("Horizon", &g_ml_lab.horizon);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140);
            ImGui::InputInt("Min converge (pt)", &g_ml_lab.min_converge);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120);
            ImGui::InputDouble("Fee (pt)", &g_ml_lab.fee, 0.0, 0.0, "%.2f");
            ImGui::SameLine();
            ImGui::TextDisabled("label +1 needs gap to close >= fee+margin");
            ImGui::SetNextItemWidth(120);
            ImGui::InputDouble("L2", &g_ml_lab.l2, 0.0, 0.0, "%.6g");

            section_label("3. OUTPUT MODEL (gate)");
            ImGui::SetNextItemWidth(420);
            ImGui::InputText("Model file", g_ml_lab.out_model,
                             sizeof(g_ml_lab.out_model));
            ImGui::SameLine();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(
                    artefact_exists ? kColPositive : kColMutedFg),
                "%s", artefact_exists
                          ? ("exists (" + std::to_string(
                                 static_cast<unsigned long long>(
                                     artefact_sz)) + " B)")
                                .c_str()
                          : "not built yet");

            section_label("SCRIPTS");
            ImGui::SetNextItemWidth(360);
            ImGui::InputText("Align script", g_ml_lab.align_exe,
                             sizeof(g_ml_lab.align_exe));
            ImGui::SetNextItemWidth(360);
            ImGui::InputText("Train script", g_ml_lab.train_exe,
                             sizeof(g_ml_lab.train_exe));
            ImGui::SameLine();
            ImGui::TextDisabled("python3, stdlib only");

            ImGui::Spacing();
            ImGui::BeginDisabled(g_ml_lab.running);
            if (ImGui::Button("TRAIN", ImVec2(140, 26)))
                ml_lab_start();
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(
                    g_ml_lab.running
                        ? kColWarnFg
                        : (g_ml_lab.status.rfind("done", 0) == 0
                               ? kColPositive
                               : kColMutedFg)),
                "%s", g_ml_lab.status.empty() ? "idle"
                                              : g_ml_lab.status.c_str());

            if (!g_ml_lab.log.empty()) {
                ImGui::BeginChild("ml_lab_log", ImVec2(0, 180),
                                  ImGuiChildFlags_Borders);
                ImGui::TextUnformatted(g_ml_lab.log.c_str());
                ImGui::EndChild();
            }
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Model status")) {
            section_label("PER-SYMBOL GATE MODELS (models/<SYM>_pair.json)");
            ImGui::TextDisabled(
                "Read-only view of pair-model artefacts for the ACTIVE symbols. "
                "Attach one via <SYM>.ml_gate_model (gate is OFF by default; "
                "only meaningful on twoleg/momentum).");
            if (ImGui::BeginTable("ml_models", 4,
                                  ImGuiTableFlags_Borders |
                                      ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Symbol");
                ImGui::TableSetupColumn("Upper file");
                ImGui::TableSetupColumn("Lower file");
                ImGui::TableSetupColumn("Size");
                ImGui::TableHeadersRow();
                for (int si = 0; si < hft::kUiSymSlots; ++si) {
                    if (s.sym[si].active == 0 || s.sym[si].name[0] == '\0')
                        continue;
                    const std::string sy(s.sym[si].name);
                    std::string low = sy;
                    for (auto& c : low)
                        c = static_cast<char>(std::tolower(
                            static_cast<unsigned char>(c)));
                    std::error_code ec;
                    const std::string up_p =
                        ml_repo_path(std::string("models/") + sy +
                                     "_pair.json");
                    const std::string lo_p =
                        ml_repo_path(std::string("models/") + low +
                                     "_pair.json");
                    const bool up = std::filesystem::is_regular_file(up_p, ec);
                    const bool lo = std::filesystem::is_regular_file(lo_p, ec);
                    std::uintmax_t sz = 0;
                    if (up) sz = std::filesystem::file_size(up_p, ec);
                    else if (lo) sz = std::filesystem::file_size(lo_p, ec);
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(sy.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(
                            up ? kColPositive : kColIdle),
                        up ? "yes" : "-");
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(
                            lo ? kColPositive : kColIdle),
                        lo ? "yes" : "-");
                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%llu",
                                static_cast<unsigned long long>(sz));
                }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Evaluate")) {
            section_label("EVALUATE IN BACKTESTER");
            ImGui::TextDisabled(
                "Send the trained artefact to the Backtester for an offline "
                "run. The Backtester stays the single replay engine; this only "
                "prefills its inputs.");
            const std::string abs_out = ml_repo_path(out_rel);
            ImGui::Text("Model: %s", abs_out.c_str());
            ImGui::BeginDisabled(!artefact_exists);
            if (ImGui::Button("Send model + ticks to Backtester",
                              ImVec2(320, 26))) {
                // Prefill the Backtester inputs; it still needs an explicit
                // RUN press, so this never starts a process by itself.
                std::snprintf(g_opts.bt_config, sizeof(g_opts.bt_config),
                              "%s", g_opts.bt_config);
                std::snprintf(g_opts.bt_ticks, sizeof(g_opts.bt_ticks),
                              "%s", trim_ws(g_ml_lab.pair_csv).c_str());
                save_ui_options();
                g_ml_lab.status = "sent to Backtester (press RUN there)";
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (!artefact_exists)
                ImGui::TextDisabled("train first: no artefact at the path");
            ImGui::Spacing();
            ImGui::TextDisabled(
                "To use this model as a cross-venue GATE, set <SYM>.ml_gate_model "
                "to this artefact on a twoleg/momentum engine (config-only, "
                "validated by --check-config). Gate is OFF by default.");
            // Fase 6: honesty banner — the gate is NOT validated yet (P0-c).
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColPrimary);
            ImGui::BeginChild("ml_nogo", ImVec2(0, 0),
                              ImGuiChildFlags_Borders |
                                  ImGuiChildFlags_AutoResizeY);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                "ML GATE: NO-GO");
            ImGui::TextWrapped(
                "Last validation (P0-c, 30-day EURUSD pair) gave mean AUC 0.509 "
                "(4/26 days > 0.55) — no edge. Gate stays OFF. Do not set "
                "<SYM>.ml_gate_model to an unvalidated artefact in production. "
                "Attach only after a model passes the gate (AUC > 0.55 across "
                "all days, net-of-cost).");
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

void draw_backtester_tab(const hft::UiSnapshot& s, hft::Nanos ui_now) {
    (void)s;
    ImGui::TextUnformatted("Backtester");
    ImGui::SameLine();
    ImGui::TextDisabled("- isolated hft_backtest process, not this window");
    ImGui::Spacing();

    ImGui::TextColored(
        ImGui::ColorConvertU32ToFloat4(kColWarnFg),
        "RUN starts a separate research process. It never opens the live UI "
        "bridge and never sends an order.");
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                           ImGui::GetContentRegionAvail().x);
    ImGui::TextDisabled(
        "stdout/stderr are captured to a log file under LOCALAPPDATA; the "
        "live engine, the live bridge and this window stay untouched. "
        "Simulation uses config keys backtest_latency_ms, "
        "backtest_slippage_points, backtest_fee_per_lot and "
        "backtest_max_ticks.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();

    section_label("INPUTS");
    ImGui::SetNextItemWidth(560);
    ImGui::InputText("Config", g_opts.bt_config, sizeof(g_opts.bt_config));
    ImGui::SetNextItemWidth(560);
    ImGui::InputText("Tick files", g_opts.bt_ticks,
                     sizeof(g_opts.bt_ticks));
    ImGui::TextDisabled("TFW1 .tfx files, S20 provider .ticks traces, or "
                        "directories; separate multiple inputs with ';'.");

    ImGui::Spacing();
    section_label("TRACE INPUTS - S20 PER PROVIDER");
    if (ImGui::Button("SCAN TRACE DIR", ImVec2(140, 24)))
        bt_scan_traces();
    ImGui::SameLine();
    ImGui::TextDisabled("%s", g_bt_trace_status.empty()
                              ? "scan to list .ticks / .tfx inputs"
                              : g_bt_trace_status.c_str());
    ImGui::SetNextItemWidth(560);
    ImGui::InputText("Trace dir", g_opts.trace_dir,
                     sizeof(g_opts.trace_dir));
    if (g_bt_trace_n > 0) {
        ImGui::BeginChild("bt_traces", ImVec2(0, 92),
                          ImGuiChildFlags_Borders);
        for (int i = 0; i < g_bt_trace_n; ++i) {
            char id[24];
            std::snprintf(id, sizeof(id), "##trace%d", i);
            bool picked = g_bt_trace_pick[i];
            if (ImGui::Checkbox(id, &picked))
                g_bt_trace_pick[i] = picked;
            ImGui::SameLine();
            ImGui::TextUnformatted(g_bt_traces[i].c_str());
        }
        ImGui::EndChild();
    }

    ImGui::Spacing();
    section_label("EXECUTION MODEL OVERRIDE - ALL VENUES");
    ImGui::Checkbox("Apply what-if overrides", &g_opts.bt_model_override);
    ImGui::BeginDisabled(!g_opts.bt_model_override);
    ImGui::SetNextItemWidth(120);
    ImGui::InputDouble("Open ms", &g_opts.bt_open_ms, 0.0, 0.0, "%.1f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120);
    ImGui::InputDouble("Close ms", &g_opts.bt_close_ms, 0.0, 0.0, "%.1f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120);
    ImGui::InputDouble("Max slip", &g_opts.bt_max_slip, 0.0, 0.0, "%.1f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120);
    ImGui::InputDouble("Zero slip %", &g_opts.bt_zero_slip, 0.0, 0.0,
                       "%.2f");
    ImGui::EndDisabled();
    ImGui::TextDisabled("Config slippage/fees/seed stay; overrides pass as "
                        "--open-ms --close-ms --max-slip --zero-slip-pct.");
    ImGui::Spacing();
    ImGui::BeginDisabled(g_bt.running);
    if (ImGui::Button("RUN ISOLATED BACKTEST", ImVec2(210, 32)))
        bt_start();
    ImGui::EndDisabled();
    if (g_bt.running) {
        ImGui::SameLine();
        if (ImGui::Button("STOP", ImVec2(90, 32))) bt_stop();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", g_bt.status.empty() ? "idle"
                                                  : g_bt.status.c_str());

    if (g_bt.process != nullptr) {
        const hft::Nanos elapsed =
            ui_now > g_bt.started_ns ? ui_now - g_bt.started_ns : 0;
        ImGui::TextDisabled("pid %u | elapsed %.1f s | log %s",
                            static_cast<unsigned>(g_bt.pid),
                            static_cast<double>(elapsed) / 1e9,
                            g_bt.log_path.c_str());
    } else if (!g_bt.log_path.empty()) {
        ImGui::TextDisabled("last log: %s", g_bt.log_path.c_str());
    } else {
        ImGui::TextDisabled("log: %s", bt_log_path().c_str());
    }

    ImGui::Spacing();
    ImGui::BeginChild("bt_results_box", ImVec2(0, 320),
                      ImGuiChildFlags_Borders);
    draw_bt_results();
    ImGui::EndChild();

    section_label("CAPTURED OUTPUT - READ ONLY");
    ImGui::SameLine();
    ImGui::Checkbox("Follow", &g_bt_follow);
    ImGui::BeginChild("bt_log", ImVec2(0, 170), ImGuiChildFlags_Borders);
    if (g_bt.log.empty()) {
        ImGui::TextDisabled(
            g_bt.running
                ? "starting..."
                : "No output yet. Press RUN ISOLATED BACKTEST.");
    } else {
        ImGui::TextUnformatted(g_bt.log.data(), g_bt.log.data() + g_bt.log.size());
        if (g_bt_follow) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
}

bool draw_workspace(const hft::UiSnapshot& s, const hft::UiMetaBlob& m,
                    bool meta_fresh, bool has_meta, bool live, bool observer,
                    bool can_control, int& sel, const char* ns,
                    std::uint64_t ui_now, const hft::UiScheduleBlob& sched,
                    bool sched_ok, bool sched_fresh,
                    const hft::UiScheduleBlobV2& sched2, bool sched2_ok,
                    const hft::UiInstanceBlobV3& tabs, bool tabs_ok,
                    hft::UiScheduleEditWriter* editor) {
    const float rail_w = 224.0f * g_font_scale;
    draw_ws_rail(m, meta_fresh, sel, rail_w);
    ImGui::SameLine();
    ImGui::BeginChild("ws_body", ImVec2(0, 0));

    if (!has_meta || m.engine_count == 0) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                           "Processor workspace needs engine metadata.");
        ImGui::TextDisabled("Relaunch hft_mvp with this build and keep the "
                            "engine running.");
        ImGui::Spacing();
        ImGui::TextDisabled("v2 snapshot counters remain visible in "
                            "Dashboard, Processors and Orders / Audit.");
        ImGui::Spacing();
        // Schedule is engine-wide and independent of per-processor meta.
        if (ImGui::BeginTabBar("ws_views_no_meta")) {
            if (ImGui::BeginTabItem("Schedule", nullptr,
                                    ws_view_flags(WsView_Schedule))) {
                g_ws.view = g_opts.ws_view = WsView_Schedule;
                draw_ws_schedule(sched, sched_ok, sched_fresh, ui_now, sched2, sched2_ok, &tabs, tabs_ok, editor, can_control);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
            g_ws_pending_view = -1;
        }
        ImGui::EndChild();
        return false;
    }
    if (sel < 0 || sel >= static_cast<int>(m.engine_count)) sel = 0;

    g_ws_sel = sel;
    const hft::UiEngineMeta& e = m.engines[sel];
    ImGui::TextUnformatted(e.name);
    ImGui::SameLine();
    ImGui::TextDisabled("%s / %s / %s", e.symbol, e.strategy,
                        proc_kind_text(e.kind));
    ImGui::SameLine();
    ImGui::TextColored(
        ImGui::ColorConvertU32ToFloat4(engine_state_color(e)), "%s",
        engine_state_text(e));
    if (!meta_fresh) {
        ImGui::SameLine();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                           "META STALE");
    }

    bool open_processors = false;
    if (ImGui::BeginTabBar("ws_views")) {
        if (ImGui::BeginTabItem("Overview", nullptr,
                               ws_view_flags(WsView_Overview))) {
            g_ws.view = g_opts.ws_view = WsView_Overview;
            open_processors |=
                draw_ws_overview(e, g_ws_hist[sel], &tabs, tabs_ok, ui_now,
                                 m.point_px, m.stale_ms);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Chart", nullptr,
                               ws_view_flags(WsView_Chart))) {
            g_ws.view = g_opts.ws_view = WsView_Chart;
            ImGui::RadioButton("30 s", &g_ws.span_sec, 30);
            ImGui::SameLine();
            ImGui::RadioButton("60 s", &g_ws.span_sec, 60);
            ImGui::SameLine();
            ImGui::RadioButton("120 s", &g_ws.span_sec, 120);
            ImGui::SameLine(0.0f, 18.0f);
            ImGui::Checkbox("Hold", &g_ws.hold);
            ImGui::SameLine();
            if (ImGui::Button("Reset", ImVec2(80, 24))) ws_reset_all();
            ImGui::SameLine(0.0f, 18.0f);
            if (ImGui::Button("SAVE TRACE", ImVec2(110, 24)))
                g_ws_trace_status = ws_save_trace(g_ws_hist[sel]);
            if (!g_ws_trace_status.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", g_ws_trace_status.c_str());
            }
            const WsHistory& h = g_ws_hist[sel];
            ImGui::TextDisabled("samples %zu  |  %.1f s window  |  "
                                "bid & ask per provider (actual prices)  |  "
                                "markers E entry / X exit / P pair / R revert",
                                h.count, static_cast<double>(g_ws.span_sec));
            section_label(e.kind == 2 ? "PRICE - BROKER A VS BROKER B"
                                      : "PRICE - FAST (cFIX) VS SLOW (MT4/5)");
            ws_price_chart(h, e, g_ws.span_sec,
                           ImGui::GetContentRegionAvail().x, 300.0f,
                           g_ws.hold);
            section_label("GAP - FAST MINUS SLOW");
            double min_gap_level = 0.0;
            double close_level = 0.0;
            if (e.kind == 1)
                min_gap_level = s.one_leg.min_gap_pts;
            else if (e.kind == 2)
                close_level = s.two_leg.combined_target;
            ws_gap_chart(h, e, min_gap_level, close_level, g_ws.span_sec,
                         ImGui::GetContentRegionAvail().x, 210.0f,
                         g_ws.hold);
            ImGui::TextDisabled("Gap history is sampled from meta v1; "
                                "it stops when the UI holds.");
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Orders", nullptr,
                                ws_view_flags(WsView_Orders))) {
            g_ws.view = g_opts.ws_view = WsView_Orders;
            draw_ws_orders(e, g_trades_blob, g_trades_seen);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Discovery", nullptr,
                                ws_view_flags(WsView_Discovery))) {
            g_ws.view = g_opts.ws_view = WsView_Discovery;
            draw_ws_discovery(e, g_trades_blob, g_trades_seen);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Log", nullptr,
                                ws_view_flags(WsView_Log))) {
            g_ws.view = g_opts.ws_view = WsView_Log;
            draw_ws_log(e);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Latency")) {
            draw_ws_latency();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Debug", nullptr,
                                ws_view_flags(WsView_Debug))) {
            g_ws.view = g_opts.ws_view = WsView_Debug;
            draw_ws_debug(s, m, e, meta_fresh, live, ns, observer,
                          can_control, ui_now);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Feed", nullptr,
                                ws_view_flags(WsView_Feed))) {
            g_ws.view = g_opts.ws_view = WsView_Feed;
            draw_ws_feed_compare(e, g_ws_hist[sel], ui_now);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Settings", nullptr,
                                ws_view_flags(WsView_Settings))) {
            g_ws.view = g_opts.ws_view = WsView_Settings;
            open_processors |= draw_ws_settings(m, e, sel, ns, observer);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Schedule", nullptr,
                                ws_view_flags(WsView_Schedule))) {
            g_ws.view = g_opts.ws_view = WsView_Schedule;
            draw_ws_schedule(sched, sched_ok, sched_fresh, ui_now, sched2, sched2_ok, &tabs, tabs_ok, editor, can_control);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
        g_ws_pending_view = -1;
    }
    ImGui::EndChild();
    return open_processors;
}

// UI-P2: detachable read-only Chart/Orders panels. They are ordinary top-level
// ImGui windows inside the single hft_ui host window; span the host across
// monitors to place them on another screen. Positions are saved in
// hft_ui_layout.ini under LOCALAPPDATA. No new engine command path.
void draw_detached_panels(const hft::UiSnapshot& s,
                          const hft::UiMetaBlob& m, bool has_meta) {
    const int idx =
        (m.engine_count > 0)
            ? clamp_int(g_ws_sel, 0, static_cast<int>(m.engine_count) - 1)
            : 0;
    if (g_opts.detach_chart) {
        ImGui::SetNextWindowSize(ImVec2(760, 560), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowPos(ImVec2(80, 70), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Chart - detached (read-only)",
                         &g_opts.detach_chart)) {
            ImGui::TextDisabled("Engine: %s",
                                m.engine_count > 0 ? m.engines[idx].name
                                                  : "no metadata");
            if (!has_meta || m.engine_count == 0) {
                ImGui::TextDisabled("META OFF / no engine - chart has no "
                                    "source.");
            } else {
                const hft::UiEngineMeta& e = m.engines[idx];
                if (ImGui::RadioButton("30 s", &g_ws.span_sec, 30)) {}
                ImGui::SameLine();
                if (ImGui::RadioButton("60 s", &g_ws.span_sec, 60)) {}
                ImGui::SameLine();
                if (ImGui::RadioButton("120 s", &g_ws.span_sec, 120)) {}
                ImGui::SameLine(0.0f, 18.0f);
                ImGui::Checkbox("Hold", &g_ws.hold);
                ImGui::SameLine();
                if (ImGui::Button("Reset", ImVec2(80, 24)))
                    ws_reset_all();
                ImGui::SameLine(0.0f, 18.0f);
                if (ImGui::Button("SAVE TRACE", ImVec2(110, 24)))
                    g_ws_trace_status = ws_save_trace(g_ws_hist[idx]);
                if (!g_ws_trace_status.empty())
                    ImGui::TextDisabled("%s",
                                        g_ws_trace_status.c_str());
                const WsHistory& h = g_ws_hist[idx];
                ws_price_chart(h, e, g_ws.span_sec,
                               ImGui::GetContentRegionAvail().x, 300.0f,
                               g_ws.hold);
                double min_gap_level = 0.0;
                double close_level = 0.0;
                if (e.kind == 1)
                    min_gap_level = s.one_leg.min_gap_pts;
                else if (e.kind == 2)
                    close_level = s.two_leg.combined_target;
                ws_gap_chart(h, e, min_gap_level, close_level,
                             g_ws.span_sec,
                             ImGui::GetContentRegionAvail().x, 210.0f,
                             g_ws.hold);
            }
        }
        ImGui::End();
    }
    if (g_opts.detach_orders) {
        ImGui::SetNextWindowSize(ImVec2(980, 430), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowPos(ImVec2(180, 150), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Orders - detached (read-only)",
                         &g_opts.detach_orders)) {
            if (!has_meta || m.engine_count == 0) {
                ImGui::TextDisabled("META OFF / no engine - no confirmed "
                                    "close journal.");
            } else {
                draw_ws_orders(m.engines[idx], g_trades_blob,
                               g_trades_seen);
            }
        }
        ImGui::End();
    }
}

} // namespace

namespace {

// S26: per-tab formatting/status helpers for the additive v3 bridge.
const char* tab_state_name(std::int32_t state) {
    switch (state) {
        case hft::UiInstanceStateRunningV3: return "RUNNING";
        case hft::UiInstanceStatePausedV3:  return "PAUSED";
        case hft::UiInstanceStateStoppedV3: return "STOPPED";
        default: return "UNKNOWN";
    }
}

ImU32 tab_state_color(std::int32_t state) {
    switch (state) {
        case hft::UiInstanceStateRunningV3: return kColPositive;
        case hft::UiInstanceStatePausedV3:  return kColWarnFg;
        case hft::UiInstanceStateStoppedV3: return kColIdle;
        default: return kColNegative;
    }
}

ImU32 pnl_color_d(double value) {
    return value > 0.0049 ? kColPositive
                          : (value < -0.0049 ? kColNegative : kColMutedFg);
}

std::string fmt_points_d(double value) {
    char b[64];
    std::snprintf(b, sizeof(b), "%+.2f pt", value);
    return b;
}

std::string fmt_money_d(double value) {
    char b[64];
    if (value > 0.0049)
        std::snprintf(b, sizeof(b), "+$%.2f", value);
    else if (value < -0.0049)
        std::snprintf(b, sizeof(b), "-$%.2f", -value);
    else
        std::snprintf(b, sizeof(b), "$0.00");
    return b;
}

std::string fmt_money_plain(double value) {
    char b[64];
    std::snprintf(b, sizeof(b), "$%.2f", value);
    return b;
}

std::string fmt_decimal_d(double value, int digits) {
    char b[64];
    std::snprintf(b, sizeof(b), "%.*f", digits, value);
    return b;
}

// Color AND shape: filled dot inside a ring, followed by the state text.
void tab_state_light(ImU32 color) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float mid = ImGui::GetTextLineHeight() * 0.5f;
    dl->AddCircleFilled(ImVec2(p.x + 6.0f, p.y + mid), 4.5f, color);
    dl->AddCircle(ImVec2(p.x + 6.0f, p.y + mid), 6.5f, color, 12, 1.5f);
    ImGui::Dummy(ImVec2(14.0f, ImGui::GetTextLineHeight()));
}

} // namespace

namespace {

// The engine may start after this UI: the Strategy Trading tab launches
// hft_mvp
// as a child process. The bridge mappings cannot be opened once at startup,
// so retry lazily (500 ms) until they exist, without blocking the frame.
template <typename T>
class BridgeLink {
public:
    explicit BridgeLink(const char* ns) : ns_(ns) {}

    void ensure(hft::Nanos now) {
        if (ptr_ != nullptr && ptr_->valid()) return;
        if (last_try_ns_ != 0 &&
            now < last_try_ns_ + static_cast<hft::Nanos>(500000000ULL))
            return;
        last_try_ns_ = now;
        ptr_.reset();
        auto opened = std::make_unique<T>(ns_);
        if (opened->valid()) ptr_ = std::move(opened);
    }

    bool valid() const { return ptr_ != nullptr && ptr_->valid(); }
    T* operator->() const { return ptr_.get(); }

private:
    const char*        ns_ = nullptr;
    std::unique_ptr<T> ptr_;
    hft::Nanos         last_try_ns_ = 0;
};

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    const char* ui_bridge_ns = std::getenv("HFT_UI_BRIDGE");
    BridgeLink<hft::UiReader> ui_reader(ui_bridge_ns);
    BridgeLink<hft::UiMetaReader> meta_reader(ui_bridge_ns);
    BridgeLink<hft::UiScheduleReader> sched_reader(ui_bridge_ns);
    BridgeLink<hft::UiScheduleReaderV2> sched2_reader(ui_bridge_ns);
    BridgeLink<hft::UiScheduleEditWriter> sched_editor(ui_bridge_ns);
    BridgeLink<hft::UiControls> ui_controls(ui_bridge_ns); // UI -> engine
    // S26: additive per-tab mapping. Missing on an older engine: the tab
    // panel simply reports "v3 off" and every v2 control keeps working.
    BridgeLink<hft::UiInstanceReaderV3> tab_reader(ui_bridge_ns);
    BridgeLink<hft::UiInstanceControlsV3> tab_controls(ui_bridge_ns);
    BridgeLink<hft::UiTradeReader> trade_reader(ui_bridge_ns);
    BridgeLink<hft::UiSymbolsReader> symbols_reader(ui_bridge_ns);
    // Offline fallback: the last Market Watch answer persisted by a previous
    // session. A live mapping (when an engine is attached) replaces it whole.
    if (load_symbols_cache(g_symbols_blob)) g_symbols_seen = true;
    hft::UiSnapshot snap{};
    hft::UiMetaBlob meta{};
    hft::UiMetaBlob meta_last{};
    hft::UiScheduleBlob sched{};
    hft::UiScheduleBlobV2 sched2{};
    hft::UiInstanceBlobV3 tab_blob{};
    bool tab_seen = false;
    int  sel_tab = 0;
    hft::Nanos tab_flatten_until = 0;
    hft::Nanos tab_flatten_at = 0;
    std::string tab_flatten_target;
    char tab_load_file[96] = {};
    char tab_clone_name[64] = {};
    bool tab_clone_ready = false;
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
    // CreateMutexW reports "already exists" via GetLastError; clear any stale
    // error first so a previous API call cannot make this UI read-only.
    SetLastError(ERROR_SUCCESS);
    HANDLE ui_mutex = CreateMutexW(nullptr, TRUE, ctl_name.c_str());
    const bool observer =
        ui_mutex != nullptr && GetLastError() == ERROR_ALREADY_EXISTS;
    bool can_control = false; // recomputed once the engine bridge exists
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
    // COM for WIC (logo decode). Reused by any future WIC work; balanced by
    // CoUninitialize at shutdown.
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    {
        // Prefer assets/logo.png next to the exe, fall back to the CWD copy.
        if (!LoadLogoTexture(L"assets\\logo.png"))
            LoadLogoTexture(L"logo.png");
    }

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;

    load_ui_options();
    g_ui_high_contrast = g_opts.high_contrast;
    g_ui_compact = g_opts.compact_density;
    g_sound_alerts = g_opts.sound_alerts;
    build_ui_fonts(static_cast<float>(g_opts.font_scale) / 100.0f);
    g_layout_ini_path = ui_state_dir() + "\\hft_ui_layout.ini";
    io.IniFilename = g_layout_ini_path.c_str();

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
    apply_oled_theme();

    bool done = false;
    auto last_frame = std::chrono::steady_clock::now();
    auto prev_frame_end = last_frame;
    // 0 Dashboard, 1 Processors, 2 Connections, 3 Strategy Trading,
    // 4 Orders / Audit, 5 Backtester, 6 Processor workspace, 7 Options
    g_ws_pending_view = g_opts.ws_view;
    int current_tab = clamp_int(g_opts.start_tab, 0, 8);
    g_help_open = !g_opts.onboarding_seen || g_first_run_launch;

    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        // Frame pacing is vsync-driven: Present(1, 0) blocks until the
        // compositor's next refresh (~16.7 ms at 60 Hz). An extra Sleep here
        // only shifted the render off the vblank boundary and halved the rate
        // (measured 33 ms frames), so no software wait is applied.
        const auto frame_start = std::chrono::steady_clock::now();
        last_frame = frame_start;

        const hft::Nanos ui_now = hft::now_ns();
        ui_reader.ensure(ui_now);
        meta_reader.ensure(ui_now);
        sched_reader.ensure(ui_now);
        sched2_reader.ensure(ui_now);
        sched_editor.ensure(ui_now);
        ui_controls.ensure(ui_now);
        tab_reader.ensure(ui_now);
        if (!observer) tab_controls.ensure(ui_now);
        trade_reader.ensure(ui_now);
        symbols_reader.ensure(ui_now);
        can_control = ui_mutex != nullptr && !observer && ui_controls.valid();

        // read engine state (read-only, seqlock-safe, ~100 ms fresh)
        const bool live = ui_reader.valid() && ui_reader->read_latest(snap);
        hft::UiSnapshot& s = snap;

        // Display clock: server EET (UTC+2/+3, DST automatic) or plain UTC.
        // Rendering only; the engine and all stored timestamps stay UTC ns.
        g_display_offset_min =
            g_opts.display_tz != 0 ? eet_offset_min(ui_now) : 0;

        // Optional diagnostics mapping. Absent = v2-only bridge.
        const bool meta_ok = meta_reader.valid() && meta_reader->read_latest(meta);
        if (meta_ok) {
            sanitize_meta(meta);
            meta_last = meta;
            meta_seen = true;
        }
        const bool meta_fresh =
            meta_ok && meta_last.ts_ns > 0 &&
            ui_now >= static_cast<hft::Nanos>(meta_last.ts_ns) &&
            ui_now - static_cast<hft::Nanos>(meta_last.ts_ns) < 2000000000LL;
        const bool has_meta = meta_seen;
        const hft::UiMetaBlob& M = meta_last;
        ws_sample(M, meta_fresh);

        // S20 schedule diagnostics (optional mapping, separate from meta v1).
        const bool sched_ok =
            sched_reader.valid() && sched_reader->read_latest(sched);
        const bool sched_fresh =
            sched_ok && sched.ts_ns > 0 &&
            ui_now >= static_cast<hft::Nanos>(sched.ts_ns) &&
            ui_now - static_cast<hft::Nanos>(sched.ts_ns) < 2000000000LL;

        // S22 additive profile diagnostics + live editor ring.
        const bool sched2_ok =
            sched2_reader.valid() &&
            sched2_reader->read_latest(sched2) &&
            sched2.ts_ns > 0 &&
            ui_now >= static_cast<hft::Nanos>(sched2.ts_ns) &&
            ui_now - static_cast<hft::Nanos>(sched2.ts_ns) <
                2000000000LL;

        // S26: additive per-tab snapshot. Absent/stale = v2-only view above.
        hft::UiInstanceBlobV3 tabs_new{};
        if (tab_reader.valid() && tab_reader->read_latest(tabs_new)) {
            tab_blob = tabs_new;
            tab_seen = true;
        }
        const bool tab_fresh =
            tab_seen && tab_blob.ts_ns > 0 &&
            ui_now >= static_cast<hft::Nanos>(tab_blob.ts_ns) &&
            ui_now - static_cast<hft::Nanos>(tab_blob.ts_ns) < 2000000000LL;

        // UI-P1: confirmed-close journal (additive mapping).
        hft::UiTradesBlob trades_new{};
        if (trade_reader.valid() &&
            trade_reader->read_latest(trades_new)) {
            g_trades_blob = trades_new;
            g_trades_seen = true;
        }

        // Strategy Trading: live Market Watch names (additive mapping).
        hft::UiSymbolsBlob symbols_new{};
        if (symbols_reader.valid() &&
            symbols_reader->read_latest(symbols_new)) {
            static hft::Nanos last_symbol_cache_ts = 0;
            if (symbols_new.ts_ns != last_symbol_cache_ts) {
                last_symbol_cache_ts = symbols_new.ts_ns;
                save_symbols_cache(symbols_new);
            }
            g_symbols_blob = symbols_new;
            g_symbols_seen = true;
        }

        // S22: poll the isolated backtest process/log at frame cadence.
        bt_poll();

        // Apply a queued font-scale rebuild at the frame boundary, before any
        // new draw data exists. Touching the atlas after UI submission would
        // leave this frame using stale texture coordinates.
        if (g_font_scale_pending != g_font_scale) {
            rebuild_ui_fonts(g_font_scale_pending);
            apply_oled_theme();
        }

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
            tab_flatten_until = 0;
            tab_flatten_target.clear();
        }
        if (flatten_arm_until != 0 && ui_now >= flatten_arm_until)
            flatten_arm_until = 0;
        if (flatten_one_until != 0 && ui_now >= flatten_one_until) {
            flatten_one_until = 0;
            flatten_one_target.clear();
        }
        if (tab_flatten_until != 0 && ui_now >= tab_flatten_until) {
            tab_flatten_until = 0;
            tab_flatten_target.clear();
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
        ImGui::BeginChild("title", ImVec2(0, 36.0f * g_font_scale),
                          ImGuiChildFlags_Borders);
        const bool engine_live =
            live && (ui_now - static_cast<hft::Nanos>(s.ts_ns)) < 2000000000LL;
        const std::int64_t bridge_ms =
            live ? (ui_now - static_cast<hft::Nanos>(s.ts_ns)) / 1000000LL : -1;
        const char* env_txt =
            meta_fresh ? (M.env[0] ? M.env : "?")
                       : (has_meta ? "STALE" : "META OFF");
        if (g_font_label != nullptr) ImGui::PushFont(g_font_label);
        // The right-hand status group is measured and right-aligned, so a
        // larger font scale or a longer bridge age cannot overprint the clock.
        char utc_t[64];
        format_utc(live ? s.ts_ns : static_cast<std::uint64_t>(ui_now), utc_t,
                   sizeof(utc_t));
        char bridge_t[40];
        std::snprintf(bridge_t, sizeof(bridge_t), "bridge %s",
                      fmt_age_ms(bridge_ms).c_str());
        const char* pill_txt = engine_live ? "ENGINE LIVE" : "ENGINE STALE";
        const float right_pad = 12.0f;
        const float right_gap = 16.0f;
        const float pill_w = 20.0f + ImGui::CalcTextSize(pill_txt).x;
        const float bridge_w = ImGui::CalcTextSize(bridge_t).x;
        const float utc_w = ImGui::CalcTextSize(utc_t).x;
        const float title_w = ImGui::GetWindowWidth();
        const float utc_x = title_w - right_pad - utc_w;
        const float bridge_x = utc_x - right_gap - bridge_w;
        const float pill_x = bridge_x - right_gap - pill_w;
        const ImVec2 title_pos = ImGui::GetWindowPos();
        ImGui::PushClipRect(title_pos,
                           ImVec2(title_pos.x + pill_x - right_gap,
                                  title_pos.y + ImGui::GetWindowHeight()),
                           true);
        const float title_line_y =
            (36.0f * g_font_scale - ImGui::GetTextLineHeight()) * 0.5f;
        // Logo at the far left (left of the env badge). Square, scaled to the
        // bar height; skipped gracefully if the texture failed to load.
        float left_x = 12.0f;
        if (g_logo_srv != nullptr && g_logo_h > 0) {
            const float logo_h = 26.0f * g_font_scale;
            const float logo_w = logo_h *
                (static_cast<float>(g_logo_w) / static_cast<float>(g_logo_h));
            const float logo_y = (36.0f * g_font_scale - logo_h) * 0.5f;
            ImGui::SetCursorPos(ImVec2(8.0f, logo_y));
            ImGui::Image(static_cast<ImTextureID>(
                             reinterpret_cast<uintptr_t>(g_logo_srv)),
                         ImVec2(logo_w, logo_h));
            left_x = 8.0f + logo_w + 12.0f;
        }
        ImGui::SetCursorPosX(left_x);
        ImGui::SetCursorPosY(title_line_y);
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
        ImGui::PopClipRect();
        ImGui::SameLine(pill_x);
        ImGui::SetCursorPosY(title_line_y);
        status_pill(engine_live, "ENGINE LIVE", "ENGINE STALE");
        ImGui::SameLine(bridge_x);
        ImGui::TextDisabled("%s", bridge_t);
        ImGui::SameLine(utc_x);
        ImGui::TextUnformatted(utc_t);
        if (g_font_label != nullptr) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor();

        // ---- Navigation bar (Fase 1: two-tier IA, indices unchanged) -------
        // Workspaces are a GROUPING layer over the existing tabs; current_tab
        // stays 0..8 so preset/hotkey/start_tab/dispatch are untouched.
        struct WsTab { const char* name; int sub[3]; }; // -1 = no sub-tab
        static const WsTab kWorkspaces[] = {
            {"Live",     {0, 1, 7}}, // Dashboard, Processors, Workspace
            {"Setup",    {2, 3, -1}}, // Connections, Strategy Trading
            {"Analyse",  {4, -1, -1}}, // Orders / Audit
            {"Research", {5, 6, -1}}, // Backtester, ML Lab
            {"Settings", {8, -1, -1}}, // Options
        };
        constexpr int kWsCount = 5;
        // Which workspace owns the current tab?
        int ws_of = 0;
        for (int w = 0; w < kWsCount; ++w)
            for (int k = 0; k < 3; ++k)
                if (kWorkspaces[w].sub[k] == current_tab) ws_of = w;
        static const char* kTabNames[] = {"Dashboard", "Processors",
            "Connections", "Strategy Trading", "Orders / Audit", "Backtester",
            "ML Lab", "Workspace", "Options"};
        const float nav_row_h = 26.0f * g_font_scale;
        const float nav_h = 6.0f * g_font_scale + nav_row_h * 2 +
                            6.0f * g_font_scale; // workspace row + sub row
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSecondary);
        ImGui::BeginChild("nav", ImVec2(0, nav_h), ImGuiChildFlags_Borders);
        // Tier 1: workspaces. Width MUST be computed INSIDE the child (which
        // already excludes window padding); computing it before BeginChild
        // overflowed and clipped Research/Settings.
        const float inner_w = ImGui::GetContentRegionAvail().x;
        const float wgap = ImGui::GetStyle().ItemSpacing.x;
        const float ws_w = (inner_w - wgap * (kWsCount - 1)) /
                           static_cast<float>(kWsCount);
        for (int w = 0; w < kWsCount; ++w) {
            if (w) ImGui::SameLine();
            ImGui::SetCursorPosY(6.0f * g_font_scale);
            const bool sel = (w == ws_of);
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  sel ? kColMagenta : kColSecondary);
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  sel ? kColBackground : kColMutedFg);
            if (ImGui::Button(kWorkspaces[w].name, ImVec2(ws_w, nav_row_h))) {
                // Clicking a workspace jumps to its first tab.
                if (kWorkspaces[w].sub[0] >= 0)
                    current_tab = kWorkspaces[w].sub[0];
            }
            ImGui::PopStyleColor(2);
        }
        // Tier 2: sub-tabs of the active workspace (only those that exist).
        const WsTab& aw = kWorkspaces[ws_of];
        ImGui::SetCursorPosY(6.0f * g_font_scale + nav_row_h + 2.0f);
        bool first_sub = true;
        for (int k = 0; k < 3; ++k) {
            const int t = aw.sub[k];
            if (t < 0) continue;
            if (!first_sub) ImGui::SameLine(0.0f, 6.0f);
            first_sub = false;
            const bool sel = (current_tab == t);
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  sel ? kColMuted : kColPrimary);
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  sel ? kColForeground : kColMutedFg);
            if (ImGui::Button(kTabNames[t])) current_tab = t;
            ImGui::PopStyleColor(2);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();

        // Alert strip under the navigation: the one line an operator must not
        // miss, concatenated from live truth (not from cached counters).
        draw_alert_bar(M, meta_fresh, has_meta, engine_live, observer,
                       static_cast<double>(bridge_ms), ui_now);

        // ---- Content area ------------------------------------------------
        // Persistent engine strip (Fase 1): engine context is visible and
        // selectable on EVERY tab, so the operator never loses "which engine
        // am I looking at?" when switching tabs. Read-only selection only.
        if (meta_fresh && M.engine_count > 0) {
            // Height must fit a button (text + 2*FramePadding) plus the child's
            // vertical padding; a fixed 26px clipped the engine name buttons.
            const ImGuiStyle& sty = ImGui::GetStyle();
            const float strip_h = ImGui::GetTextLineHeight() +
                                  2.0f * sty.FramePadding.y +
                                  2.0f * sty.WindowPadding.y + 2.0f;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColPrimary);
            ImGui::BeginChild("engstrip", ImVec2(0, strip_h),
                              ImGuiChildFlags_Borders);
            if (g_font_caption != nullptr) ImGui::PushFont(g_font_caption);
            ImGui::TextDisabled("ENGINES");
            ImGui::SameLine();
            if (g_font_caption != nullptr) ImGui::PopFont();
            for (std::uint32_t i = 0; i < M.engine_count; ++i) {
                if (i) ImGui::SameLine();
                const auto& e = M.engines[i];
                const bool sel = (sel_engine == static_cast<int>(i));
                const ImU32 dot = engine_state_color(e);
                char label[96];
                std::snprintf(label, sizeof(label), "\xE2\x97\x8F %s##rail%d",
                              e.name[0] ? e.name : "?",
                              static_cast<int>(i));
                ImGui::PushStyleColor(ImGuiCol_Button,
                                      sel ? kColMuted : kColSecondary);
                ImGui::PushStyleColor(
                    ImGuiCol_Text,
                    sel ? kColForeground : kColMutedFg);
                if (ImGui::Button(label)) {
                    if (sel_engine != static_cast<int>(i)) {
                        sel_engine = static_cast<int>(i);
                        flatten_one_until = 0;
                        flatten_one_target.clear();
                    }
                }
                ImGui::PopStyleColor(2);
                // State dot drawn over the button's left edge (text+colour).
                const ImVec2 p = ImGui::GetItemRectMin();
                ImGui::GetWindowDrawList()->AddCircleFilled(
                    ImVec2(p.x - 2.0f,
                           p.y + ImGui::GetItemRectSize().y * 0.5f),
                    3.0f, meta_fresh ? dot : kColIdle);
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            // Why-blocked one-liner (Fase 4): the single most useful live
            // answer, surfaced on every tab without switching to Debug. Derived
            // from meta v1 (read-only); the full matrix stays in Workspace.
            if (g_opts.debug_gate_summary && meta_fresh &&
                sel_engine >= 0 &&
                sel_engine < static_cast<int>(M.engine_count)) {
                const auto& se = M.engines[sel_engine];
                const char* why = nullptr;
                if (!M.entries_enabled) why = "entries disabled (cooldown/recovery)";
                else if (se.entries_paused || se.stopped) why = "engine paused/stopped";
                else if (se.exec_blocked) why = "execution guard blocked";
                else if (se.slip_blocked) why = "slippage guard blocked";
                else if (feed_state_code(se.fast, ui_now, M.stale_ms) != 2)
                    why = "fast feed stale";
                else if (feed_state_code(se.slow, ui_now, M.stale_ms) != 2)
                    why = "slow feed stale";
                if (why != nullptr) {
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                        "WHY BLOCKED \xE2\x96\xB8 %s [%s]", why, se.name);
                } else {
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(kColPositive),
                        "ENTRIES OPEN [%s]", se.name);
                }
            }
        }
        const float status_h = 28.0f * g_font_scale;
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
            // The symbol a leg really trades is the terminal's name, not the
            // config spelling. Show it so a suffix mismatch is visible before
            // an order is sent rather than after a broker rejection.
            if (g_symbols_seen && g_symbols_blob.venue_count > 0) {
                ImGui::SameLine();
                ImGui::TextDisabled("|");
                for (std::uint32_t vi = 0;
                     vi < g_symbols_blob.venue_count; ++vi) {
                    const auto& v = g_symbols_blob.venues[vi];
                    if (v.active_wire[0] == '\0') continue;
                    ImGui::SameLine();
                    if (vi) ImGui::TextDisabled(" ");
                    ImGui::SameLine();
                    ImGui::Text("v%u %s", static_cast<unsigned>(v.venue_id),
                                v.active_wire);
                }
            }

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
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("V2-only bridge: no engine metadata for "
                                    "feed, guard or per-processor diagnostics. "
                                    "Relaunch hft_mvp with this build for the "
                                    "full view.");
    ImGui::PopTextWrapPos();
    // Fase 6: persistent NO-GO banner so the operator sees it on every ML Lab
    // sub-tab, not only at the attach step.
    ImGui::TextColored(
        ImGui::ColorConvertU32ToFloat4(kColWarnFg),
        "GATE STATUS: NO-GO \xE2\x80\x94 gate OFF (P0-c mean AUC 0.509). "
        "Do not attach an unvalidated model to <SYM>.ml_gate_model.");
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
            const float ctrl_h = 28.0f * g_font_scale;
            const char* pause_lab =
                paused_now ? "Resume entries" : "Pause entries";
            if (ImGui::Button(
                    pause_lab,
                    ImVec2(ImGui::CalcTextSize(pause_lab).x + 28.0f,
                           ctrl_h))) {
                entries_pause_ui = !paused_now;
                ui_controls->push_command(paused_now ? hft::UiCmdResumeEntries
                                                    : hft::UiCmdPauseEntries);
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(!present);
            const char* stop_lab =
                stopped ? "START processor" : "STOP processor";
            if (ImGui::Button(
                    stop_lab,
                    ImVec2(ImGui::CalcTextSize(stop_lab).x + 28.0f,
                           ctrl_h))) {
                ui_controls->push_command(stopped ? hft::UiCmdStrategyStart
                                                 : hft::UiCmdStrategyStop,
                                         tgt);
            }
            ImGui::EndDisabled();
            // Fase 2 preflight: when START/STOP is disabled, say WHY next to it
            // (never a bare grey button). This mirrors the Setup preflight.
            if (!present || !can_control) {
                const char* why = !present
                    ? "engine not present on this bridge"
                    : "read-only (observer / no control)";
                ImGui::SameLine();
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                    "START disabled: %s", why);
            }
            // A pair is one position: the button reaches every leg of the
            // symbol, and the label says so before it is pressed.
            if (hedge_sel) {
                ImGui::SameLine();
                ImGui::TextDisabled("pair: START/STOP reaches both legs");
            }
            ImGui::EndDisabled();

            ImGui::Spacing();
            ImGui::Separator();
            section_label("EMERGENCY CLOSE - PRESS AND HOLD 0.8 s");
            ImGui::SameLine();
            ImGui::TextDisabled("quick click is ignored - Esc cancels the arm");

            ImGui::BeginDisabled(!can_control);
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
                if (hold_button(fl, ImVec2(200, 28), 0.8f, kColDangerSolid,
                                kColDangerHover, kColForeground) &&
                    ui_now >= flatten_one_at + 500000000LL) {
                    ui_controls->push_command(hft::UiCmdFlattenAll, tgt);
                    flatten_one_until = 0;
                    flatten_one_target.clear();
                    flatten_arm_until = 0;
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(
                        "Press and hold 0.8 s to flatten %s.\n"
                        "A quick click is ignored. Esc cancels.",
                        tgt);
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
                if (hold_button(fl, ImVec2(200, 28), 0.8f,
                                kColDangerSolid, kColDangerHover,
                                kColForeground)) {
                    flatten_one_until = ui_now + 5000000000LL;
                    flatten_one_at = ui_now;
                    flatten_one_target = tgt;
                    flatten_arm_until = 0;
                    tab_flatten_until = 0;
                    tab_flatten_target.clear();
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(
                        "Press and hold 0.8 s to arm. A quick click is "
                        "ignored. Esc cancels.");
            }
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 24.0f);
            ImGui::BeginDisabled(open_all <= 0);
            if (flatten_arm_until != 0) {
                char fl[96];
                const int secs_left = static_cast<int>(
                    (flatten_arm_until - ui_now + 999999999LL) / 1000000000LL);
                std::snprintf(fl, sizeof(fl), "CONFIRM ALL (%d)",
                              open_all);
                if (hold_button(fl, ImVec2(200, 28), 0.8f, kColDangerSolid,
                                kColDangerHover, kColForeground) &&
                    ui_now >= flatten_arm_at + 500000000LL) {
                    ui_controls->push_command(hft::UiCmdFlattenAll);
                    flatten_arm_until = 0;
                    flatten_one_until = 0;
                    flatten_one_target.clear();
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(
                        "Press and hold 0.8 s to close every position.\n"
                        "A quick click is ignored. Esc cancels.");
                ImGui::SameLine();
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                    "Esc cancels - %ds", secs_left);
            } else {
                char fl[64];
                std::snprintf(fl, sizeof(fl), "FLATTEN ALL (%d)", open_all);
                if (hold_button(fl, ImVec2(200, 28), 0.8f, kColDangerSolid,
                                kColDangerHover, kColForeground)) {
                    flatten_arm_until = ui_now + 5000000000LL;
                    flatten_arm_at = ui_now;
                    flatten_one_until = 0;
                    flatten_one_target.clear();
                    tab_flatten_until = 0;
                    tab_flatten_target.clear();
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(
                        "Press and hold 0.8 s to arm FLATTEN ALL. A quick "
                        "click is ignored. Esc cancels.");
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
            ImGui::Spacing();
            section_label("STRATEGY TABS (S3 / bridge v3)");
            if (!tab_seen) {
                ImGui::TextDisabled(
                    "V3 tab bridge not available - engine is v2-only or not "
                    "running. Processor controls above remain active.");
            } else {
                const int tab_count = clamp_int(
                    tab_blob.instance_count, 0,
                    static_cast<int>(hft::kUiV3MaxInstances));
                const std::int64_t tab_age_ns =
                    (tab_blob.ts_ns > 0 &&
                     ui_now >= static_cast<hft::Nanos>(tab_blob.ts_ns))
                        ? static_cast<std::int64_t>(
                              ui_now - static_cast<hft::Nanos>(tab_blob.ts_ns))
                        : 0;
                if (!tab_fresh) {
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                        "TAB SNAPSHOT STALE - last engine publish %s ago; "
                        "lifecycle buttons are disabled",
                        fmt_age_ms(tab_age_ns / 1000000LL).c_str());
                }

                if (tab_count <= 0) {
                    sel_tab = -1;
                    ImGui::TextDisabled("Engine reports no strategy tabs.");
                } else {
                    if (sel_tab < 0 || sel_tab >= tab_count) {
                        sel_tab = 0;
                        tab_clone_ready = false;
                    }
                    ImGui::TextDisabled("Tabs");
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::Text("%d / %d", tab_count, tab_blob.max_instances);
                    ImGui::SameLine(0.0f, 28.0f);
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(pnl_color_d(
                            tab_blob.session_profit_currency)),
                        "Session P&L %s  (%s)",
                        fmt_money_d(tab_blob.session_profit_currency).c_str(),
                        fmt_points_d(tab_blob.session_profit_points).c_str());
                    ImGui::SameLine(0.0f, 28.0f);
                    ImGui::TextDisabled("Equity ~");
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::Text(
                        "%s",
                        fmt_money_plain(tab_blob.account_equity).c_str());
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip(
                            "Configured sizing baseline plus session P&L. "
                            "The broker remains the account-equity source of "
                            "truth.");

                    const float vis_rows =
                        static_cast<float>(tab_count < 8 ? tab_count : 8);
                    const float tabs_h =
                        vis_rows * kRowHeight +
                        ImGui::GetTextLineHeightWithSpacing() + 6.0f;
                    const ImGuiTableFlags tab_flags =
                        ImGuiTableFlags_Borders |
                        ImGuiTableFlags_RowBg |
                        ImGuiTableFlags_ScrollY |
                        ImGuiTableFlags_ScrollX |
                        ImGuiTableFlags_SizingFixedFit;
                    if (ImGui::BeginTable("tabs_v3", 12, tab_flags,
                                          ImVec2(0, tabs_h))) {
                        ImGui::TableSetupScrollFreeze(1, 1);
                        ImGui::TableSetupColumn(
                            "state", ImGuiTableColumnFlags_WidthFixed, 104.0f);
                        ImGui::TableSetupColumn(
                            "tab", ImGuiTableColumnFlags_WidthFixed, 125.0f);
                        ImGui::TableSetupColumn(
                            "strategy", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                        ImGui::TableSetupColumn(
                            "symbol", ImGuiTableColumnFlags_WidthFixed, 72.0f);
                        ImGui::TableSetupColumn(
                            "v", ImGuiTableColumnFlags_WidthFixed, 32.0f);
                        ImGui::TableSetupColumn(
                            "sig", ImGuiTableColumnFlags_WidthFixed, 62.0f);
                        ImGui::TableSetupColumn(
                            "ord", ImGuiTableColumnFlags_WidthFixed, 62.0f);
                        ImGui::TableSetupColumn(
                            "fills/cls", ImGuiTableColumnFlags_WidthFixed, 82.0f);
                        ImGui::TableSetupColumn(
                            "real pt", ImGuiTableColumnFlags_WidthFixed, 86.0f);
                        ImGui::TableSetupColumn(
                            "float pt", ImGuiTableColumnFlags_WidthFixed,
                            86.0f);
                        ImGui::TableSetupColumn(
                            "P&L $", ImGuiTableColumnFlags_WidthFixed, 92.0f);
                        ImGui::TableSetupColumn(
                            "mark", ImGuiTableColumnFlags_WidthFixed, 78.0f);
                        ImGui::TableHeadersRow();

                        for (int i = 0; i < tab_count; ++i) {
                            const hft::UiInstanceV3& row =
                                tab_blob.instances[i];
                            const ImU32 stc = tab_state_color(row.state);
                            ImGui::PushID(i);
                            ImGui::TableNextRow(ImGuiTableRowFlags_None,
                                                kRowHeight);
                            ImGui::TableNextColumn();
                            tab_state_light(stc);
                            ImGui::SameLine(0.0f, 2.0f);
                            ImGui::TextColored(
                                ImGui::ColorConvertU32ToFloat4(stc), "%s",
                                tab_state_name(row.state));
                            ImGui::TableNextColumn();
                            if (ImGui::Selectable(
                                    row.name, sel_tab == i,
                                    ImGuiSelectableFlags_SpanAllColumns |
                                        ImGuiSelectableFlags_AllowOverlap,
                                    ImVec2(0, kRowHeight))) {
                                if (sel_tab != i) {
                                    sel_tab = i;
                                    tab_clone_ready = false;
                                    tab_load_file[0] = '\0';
                                }
                                tab_flatten_until = 0;
                                tab_flatten_target.clear();
                            }
                            if (ImGui::IsItemHovered() &&
                                row.preset[0] != '\0')
                                ImGui::SetTooltip("%s", row.preset);
                            ImGui::TableNextColumn();
                            ImGui::TextDisabled("%s", row.strategy);
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(row.symbol);
                            ImGui::TableNextColumn();
                            ImGui::Text("%u", row.trade_venue);
                            ImGui::TableNextColumn();
                            right_text("%llu",
                                       static_cast<unsigned long long>(
                                           row.signals));
                            ImGui::TableNextColumn();
                            right_text("%llu",
                                       static_cast<unsigned long long>(
                                           row.orders));
                            ImGui::TableNextColumn();
                            right_text(
                                "%llu / %llu",
                                static_cast<unsigned long long>(row.fills),
                                static_cast<unsigned long long>(row.closes));
                            ImGui::TableNextColumn();
                            ImGui::TextColored(
                                ImGui::ColorConvertU32ToFloat4(
                                    pnl_color_d(row.realized_points)),
                                "%s", fmt_points_d(row.realized_points).c_str());
                            ImGui::TableNextColumn();
                            ImGui::TextColored(
                                ImGui::ColorConvertU32ToFloat4(
                                    pnl_color_d(row.floating_points)),
                                "%s", fmt_points_d(row.floating_points).c_str());
                            ImGui::TableNextColumn();
                            const double row_pnl =
                                row.realized_currency + row.floating_currency;
                            ImGui::TextColored(
                                ImGui::ColorConvertU32ToFloat4(
                                    pnl_color_d(row_pnl)),
                                "%s", fmt_money_d(row_pnl).c_str());
                            ImGui::TableNextColumn();
                            if (row.mark_px > 0.0)
                                right_text("%s",
                                           fmt_decimal_d(row.mark_px, 5)
                                               .c_str());
                            else
                                right_text("-");
                            ImGui::PopID();
                        }
                        ImGui::EndTable();
                    }

                    const hft::UiInstanceV3& row = tab_blob.instances[sel_tab];
                    if (!tab_clone_ready) {
                        std::snprintf(tab_clone_name,
                                      sizeof(tab_clone_name), "%s-2",
                                      row.name);
                        tab_clone_ready = true;
                    }
                    const bool can_push =
                        can_control && tab_controls.valid() && tab_fresh &&
                        !observer;
                    const auto queue_tab = [&](std::uint32_t kind,
                                               const char* arg) {
                        if (!can_push) return;
                        tab_controls->push_command(kind, row.name, arg);
                        tab_flatten_until = 0;
                        tab_flatten_target.clear();
                    };

                    ImGui::Spacing();
                    section_label("TAB ACTIONS");
                    ImGui::Text("%s", row.name);
                    ImGui::SameLine(0.0f, 8.0f);
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(
                            tab_state_color(row.state)),
                        "%s", tab_state_name(row.state));
                    ImGui::SameLine(0.0f, 12.0f);
                    ImGui::TextDisabled("%s %s  |  v%u  |  %s%s",
                                        row.strategy, row.symbol,
                                        row.trade_venue,
                                        row.scheduler[0] ? row.scheduler
                                                          : "global",
                                        row.paired ? "  |  PAIR (clone/load "
                                                      "rejected)"
                                                     : "");
                    ImGui::TextDisabled("preset: %s",
                                        row.preset[0] ? row.preset : "-");
                    char tab_next[16] = "-";
                    const std::int64_t tab_next_ns =
                        static_cast<std::int64_t>(
                            row.schedule_next_ns);
                    if (tab_next_ns > 0)
                        format_utc_short(
                            static_cast<std::uint64_t>(tab_next_ns),
                            tab_next, sizeof(tab_next));
                    ImGui::TextDisabled(
                        "scheduler %s  |  %s  |  next %s",
                        row.scheduler[0] ? row.scheduler : "global",
                        schedule_state_text(static_cast<hft::ScheduleState>(
                            row.schedule_state)),
                        tab_next);
                    ImGui::Text(
                        "signals %llu   orders %llu   fills %llu   "
                        "closes %llu",
                        static_cast<unsigned long long>(row.signals),
                        static_cast<unsigned long long>(row.orders),
                        static_cast<unsigned long long>(row.fills),
                        static_cast<unsigned long long>(row.closes));
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(
                            pnl_color_d(row.realized_points)),
                        "realized %s", fmt_points_d(row.realized_points).c_str());
                    ImGui::SameLine(0.0f, 18.0f);
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(
                            pnl_color_d(row.floating_points)),
                        "floating %s",
                        fmt_points_d(row.floating_points).c_str());
                    ImGui::SameLine(0.0f, 18.0f);
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(
                            pnl_color_d(row.realized_currency +
                                       row.floating_currency)),
                        "currency %s",
                        fmt_money_d(row.realized_currency +
                                    row.floating_currency).c_str());
                    if (row.mark_px > 0.0) {
                        ImGui::SameLine(0.0f, 18.0f);
                        ImGui::TextDisabled("mark %.5f", row.mark_px);
                    }
                    ImGui::Separator();

                    ImGui::BeginDisabled(
                        !can_push ||
                        row.state != hft::UiInstanceStateStoppedV3);
                    if (ImGui::Button("Start", ImVec2(78, 28)))
                        queue_tab(hft::UiInstanceCmdStartV3, nullptr);
                    ImGui::EndDisabled();
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::BeginDisabled(
                        !can_push ||
                        row.state != hft::UiInstanceStateRunningV3);
                    if (ImGui::Button("Pause", ImVec2(78, 28)))
                        queue_tab(hft::UiInstanceCmdPauseV3, nullptr);
                    ImGui::EndDisabled();
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::BeginDisabled(
                        !can_push ||
                        row.state != hft::UiInstanceStatePausedV3);
                    if (ImGui::Button("Resume", ImVec2(78, 28)))
                        queue_tab(hft::UiInstanceCmdResumeV3, nullptr);
                    ImGui::EndDisabled();
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::BeginDisabled(
                        !can_push ||
                        row.state == hft::UiInstanceStateStoppedV3);
                    if (ImGui::Button("Stop", ImVec2(78, 28)))
                        queue_tab(hft::UiInstanceCmdStopV3, nullptr);
                    ImGui::EndDisabled();
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::BeginDisabled(!can_push);
                    if (ImGui::Button("Save preset", ImVec2(110, 28)))
                        queue_tab(hft::UiInstanceCmdSavePresetV3, nullptr);
                    ImGui::EndDisabled();
                    ImGui::SameLine(0.0f, 18.0f);
                    ImGui::BeginDisabled(!can_push);
                    if (tab_flatten_until != 0 &&
                        tab_flatten_target == row.name) {
                        const int secs_left = static_cast<int>(
                            (tab_flatten_until - ui_now + 999999999LL) /
                            1000000000LL);
                        char fl[96];
                        std::snprintf(
                            fl, sizeof(fl), "CONFIRM TAB (%ds) - HOLD",
                            secs_left);
                        if (hold_button(fl, ImVec2(205, 28), 0.8f,
                                        kColDangerSolid, kColDangerHover,
                                        kColForeground) &&
                            ui_now >= tab_flatten_at + 500000000LL) {
                            queue_tab(hft::UiInstanceCmdFlattenV3, nullptr);
                            tab_flatten_until = 0;
                            tab_flatten_target.clear();
                        }
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip(
                                "Press and hold 0.8 s to flatten tab %s.\n"
                                "A quick click is ignored. Esc cancels.",
                                row.name);
                    } else if (hold_button("Flatten tab - HOLD",
                                           ImVec2(205, 28), 0.8f,
                                           kColDangerSolid,
                                           kColDangerHover, kColForeground)) {
                        flatten_arm_until = 0;
                        flatten_one_until = 0;
                        flatten_one_target.clear();
                        tab_flatten_until = ui_now + 5000000000LL;
                        tab_flatten_at = ui_now;
                        tab_flatten_target = row.name;
                    }
                    ImGui::EndDisabled();

                    ImGui::Spacing();
                    ImGui::SetNextItemWidth(260.0f);
                    ImGui::InputTextWithHint(
                        "##tab_load_file",
                        "preset file (empty = canonical)", tab_load_file,
                        sizeof(tab_load_file));
                    ImGui::SameLine();
                    ImGui::BeginDisabled(
                        !can_push ||
                        row.state != hft::UiInstanceStateStoppedV3 ||
                        row.paired != 0);
                    if (ImGui::Button("Load preset", ImVec2(110, 28)))
                        queue_tab(hft::UiInstanceCmdLoadPresetV3,
                                  tab_load_file[0] ? tab_load_file : nullptr);
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip(
                            "Engine requires stopped + flat + no in-flight "
                            "order + no fill/close history.");
                    ImGui::EndDisabled();

                    ImGui::SetNextItemWidth(260.0f);
                    ImGui::InputTextWithHint("##tab_clone_name",
                                             "new tab name", tab_clone_name,
                                             sizeof(tab_clone_name));
                    ImGui::SameLine();
                    ImGui::BeginDisabled(
                        !can_push || row.paired != 0 ||
                        tab_blob.instance_count >= tab_blob.max_instances);
                    if (ImGui::Button("Clone tab", ImVec2(110, 28)))
                        queue_tab(hft::UiInstanceCmdCloneV3,
                                  tab_clone_name);
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::TextDisabled(
                        "new tab always starts STOPPED");

                    if (observer) {
                        ImGui::TextColored(
                            ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                            "Observer mode: tab lifecycle controls are "
                            "read-only.");
                    } else if (!can_push) {
                        ImGui::TextColored(
                            ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                            "Tab bridge stale - waiting for the engine "
                            "before enabling controls.");
                    }
                    ImGui::Spacing();
                    ImGui::Separator();
                }
            }
            ImGui::EndChild();
        } else if (current_tab == 2) {
            ImGui::BeginChild("conn", content_sz);
            hft::ui::draw_connections_tab(s, M, live, meta_fresh, has_meta,
                                         observer, can_control, ui_now,
                                         g_conn_prefs);
            if (g_conn_prefs.dirty) {
                save_ui_options();
                g_conn_prefs.dirty = false;
            }
            ImGui::EndChild();
        } else if (current_tab == 3) {
            ImGui::BeginChild("strat", content_sz);
            const bool symbols_fresh =
                g_symbols_seen && g_symbols_blob.ts_ns > 0 &&
                ui_now >= static_cast<hft::Nanos>(g_symbols_blob.ts_ns) &&
                ui_now - static_cast<hft::Nanos>(g_symbols_blob.ts_ns) <
                    180000000000LL;  // engine refreshes every 30 s; tolerate
                                     // several missed answers before labeling
            hft::ui::draw_strategy_tab(
                s, M, g_symbols_blob, symbols_fresh, live, meta_fresh,
                has_meta, observer, can_control,
                can_control ? ui_controls.operator->() : nullptr,
                ui_now, g_conn_prefs);
            if (g_conn_prefs.dirty) {
                save_ui_options();
                g_conn_prefs.dirty = false;
            }
            ImGui::EndChild();
        } else if (current_tab == 5) {
            ImGui::BeginChild("bt", content_sz);
            draw_backtester_tab(s, ui_now);
            ImGui::EndChild();
        } else if (current_tab == 4) {
            ImGui::BeginChild("audit", content_sz);
            ImGui::TextUnformatted("Orders / Audit");
            ImGui::SameLine();
            ImGui::TextDisabled("- newest first - %zu events",
                                g_audit_tail_len);

            static bool audit_hold = false;
            static bool audit_hover_pause = false;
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
            if (!audit_hold && !audit_hover_pause) {
                hft::UiAuditEvent ev[128];
                const std::size_t n =
                    ui_reader.valid() ? ui_reader->drain_audit(ev, 128, &missed)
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
            else if (audit_hover_pause)
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(kColWarnFg),
                    "PAUSED while the pointer is over a row - move away to "
                    "resume");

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
                bool row_hovered = false;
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
                    char ts[64];
                    format_utc(e.ts_ns, ts, sizeof(ts));
                    const auto cell_tip = [&] {
                        if (!ImGui::IsItemHovered()) return;
                        row_hovered = true;
                        ImGui::SetTooltip(
                            "time   %s\nengine %s\nkind   %s\n\n%s",
                            ts, e.engine, audit_kind_name(e.kind), e.text);
                    };
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", ts);
                    cell_tip();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(e.engine);
                    cell_tip();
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
                    cell_tip();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(e.text);
                    cell_tip();
                }
                if (visible_rows == 0) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("No audit events match the filter.");
                }
                ImGui::EndTable();
                audit_hover_pause = row_hovered;
            }
            ImGui::EndChild();
        } else if (current_tab == 6) {
            ImGui::BeginChild("ml_lab", content_sz);
            draw_ml_lab_tab(s, ui_now);
            ImGui::EndChild();
        } else if (current_tab == 7) {
            ImGui::BeginChild("workspace", content_sz);
            if (draw_workspace(s, M, meta_fresh, has_meta, live, observer,
                               can_control, sel_engine, ui_bridge_ns, ui_now,
                               sched, sched_ok, sched_fresh,
                               sched2, sched2_ok, tab_blob, tab_fresh,
                               sched_editor.operator->()))
                current_tab = 1;
            ImGui::EndChild();
        } else if (current_tab == 8) {
            ImGui::BeginChild("options", content_sz);
            draw_ws_options(M, has_meta, ui_bridge_ns, observer, can_control,
                            current_tab);
            ImGui::EndChild();
        }
        // ---- Status bar ----------------------------------------------------
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSecondary);
        ImGui::SetCursorScreenPos(
            ImVec2(view.x, view.y + view_sz.y - status_h));
        ImGui::BeginChild("status", ImVec2(view_sz.x, status_h),
                          ImGuiChildFlags_Borders);
        sample_sys_stats(g_sys);
        char status1[512];
        if (meta_fresh && M.engine_count > 0) {
            std::uint32_t pick = 0;
            for (std::uint32_t i = 0; i < M.engine_count; ++i)
                if (M.engines[i].open_positions > 0) {
                    pick = i;
                    break;
                }
            const auto& se = M.engines[pick];
            // Bridge, feed ages, spacing, signals/orders and the clock live in
            // the title bar / Dashboard / Workspace; the status bar keeps only
            // machine health + identity so nothing is duplicated.
            std::snprintf(status1, sizeof(status1),
                          "CPU %.0f%%  MEM %.0f%%  DISK %.0f%%  |  %s %s  |  "
                          "engine %s  |  up %s  |  PID %u",
                          g_sys.cpu_pct, g_sys.mem_pct, g_sys.disk_pct, M.env,
                          M.mode, se.name, fmt_uptime_ns(s.uptime_ns).c_str(),
                          M.pid);
        } else {
            std::snprintf(status1, sizeof(status1),
                          "CPU %.0f%%  MEM %.0f%%  DISK %.0f%%  |  v2 bridge  |  "
                          "ticks %llu  |  orders %llu",
                          g_sys.cpu_pct, g_sys.mem_pct, g_sys.disk_pct,
                          static_cast<unsigned long long>(s.ticks_popped),
                          static_cast<unsigned long long>(s.orders_sent));
        }
        const float status_y = 5.0f * g_font_scale;
        ImGui::SetCursorPosX(12);
        ImGui::SetCursorPosY(status_y);
        ImGui::TextUnformatted(status1);
        // Copyright, bottom-right of the status bar (right-aligned, muted).
        if (g_font_label != nullptr) ImGui::PushFont(g_font_label);
        const float cr_w = ImGui::CalcTextSize(kUiCopyright).x;
        ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - cr_w);
        ImGui::SetCursorPosY(status_y);
        ImGui::TextDisabled("%s", kUiCopyright);
        if (g_font_label != nullptr) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor();

        ImGui::End(); // root
        ImGui::PopStyleVar(2); // WindowRounding + WindowBorderSize (pushed pre-Begin)

        // UI-P2 global shortcuts. Trading actions only apply while Processors
        // is the visible tab; the keyboard adds no hidden route elsewhere.
        if (g_opts.hotkeys_enabled) {
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_K)) {
                g_cmd_palette_open = !g_cmd_palette_open;
                g_cmd_palette_focus = g_cmd_palette_open;
                g_help_open = false;
            }
            if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F1)) {
                g_help_open = !g_help_open;
                g_cmd_palette_open = false;
            }
            if (current_tab == 1 && can_control && meta_fresh &&
                M.engine_count > 0) {
                const int si = clamp_int(
                    sel_engine, 0, static_cast<int>(M.engine_count) - 1);
                const char* htgt = M.engines[si].name;
                if (ImGui::IsKeyPressed(ImGuiKey_F5) && htgt[0] != '\0') {
                    ui_controls->push_command(
                        M.engines[si].stopped ? hft::UiCmdStrategyStart
                                             : hft::UiCmdStrategyStop,
                        htgt);
                }
                if (io.KeyCtrl && io.KeyShift &&
                    ImGui::IsKeyPressed(ImGuiKey_F)) {
                    int open_all = 0;
                    for (std::uint32_t i = 0; i < M.engine_count; ++i)
                        open_all += M.engines[i].open_positions;
                    if (open_all > 0) {
                        flatten_arm_until = ui_now + 5000000000LL;
                        flatten_arm_at = ui_now;
                        flatten_one_until = 0;
                        flatten_one_target.clear();
                    }
                }
            }
        }
        draw_command_palette(current_tab);
        draw_help_window(M, meta_fresh, has_meta, live, observer,
                         can_control);
        draw_detached_panels(s, M, has_meta);

        ImGui::Render();

        // CPU work for this frame, measured before Present() blocks on vsync.
        const float work_ms = std::chrono::duration<float, std::milli>(
                                  std::chrono::steady_clock::now() -
                                  frame_start).count();
        g_frame_stats.last_ms = work_ms;
        if (g_frame_stats.samples == 0)
            g_frame_stats.avg_ms = work_ms;
        else
            g_frame_stats.avg_ms += (work_ms - g_frame_stats.avg_ms) * 0.05f;
        if (work_ms > g_frame_stats.max_ms) g_frame_stats.max_ms = work_ms;
        ++g_frame_stats.samples;
        ++g_frame_stats.frames;

        const float clear[4] = {0.008f, 0.024f, 0.090f, 1.0f};
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_pSwapChain->Present(1, 0);
        // Rendered frame interval (includes vsync + throttle). This is the
        // rate the operator actually sees; work_ms above is the CPU part.
        const auto frame_end = std::chrono::steady_clock::now();
        const float interval_ms = std::chrono::duration<float, std::milli>(
                                      frame_end - prev_frame_end).count();
        prev_frame_end = frame_end;
        if (interval_ms > 0.0f && interval_ms < 1000.0f)
            g_frame_stats.interval_ms = interval_ms; // vsync-bound rate
    }

    save_ui_options(); // persist layout choices (UI-only, outside the repo)
    hft::ui::close_engine_child(); // detach; the engine keeps running
    bt_stop();         // never leave an isolated backtest process behind

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (g_logo_srv != nullptr) { g_logo_srv->Release(); g_logo_srv = nullptr; }
    CoUninitialize();
    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}
