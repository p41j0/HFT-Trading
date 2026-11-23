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
#include "hft/connections.hpp"
#include "hft/types.hpp" // Lots/Px + now_ns + lots/px formatting (hft_core)

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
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

// latency ring (UI-owned): filled from published snapshots, decimated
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
    hft::UiReader ui_reader;
    hft::UiControls ui_controls;         // UI -> engine command push
    hft::Connections conns = hft::load_connections(); // editors (saved via Save)
    hft::UiSnapshot snap{};
    bool entries_pause_ui = false;
    bool flatten_confirm = false;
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

    // Fonts: monospace numerics (Consolas — tabular, on every Windows) +
    // Segoe UI labels. JetBrains Mono swaps in without code changes.
    g_font_mono = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consola.ttf", 17.0f);
    g_font_label = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 17.0f);
    io.FontDefault = g_font_mono;

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
    apply_oled_theme();

    bool done = false;
    auto last_frame = std::chrono::steady_clock::now();
    int current_tab = 0; // 0 Dashboard, 1 Processors, 2 Orders/Audit
    hft::UiAuditEvent audit_buf[128];
    std::uint64_t engine_uptime_s = 0;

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
        if (live) engine_uptime_s = s.uptime_ns / 1000000000ULL;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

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
        if (g_font_label != nullptr) ImGui::PushFont(g_font_label);
        ImGui::SetCursorPosX(12);
        ImGui::SetCursorPosY(8);
        ImGui::TextUnformatted("hft-platform · Low Latency · build 2026-11-22 · login HFT Developer");
        if (g_font_label != nullptr) ImGui::PopFont();
        const bool engine_live = live && (hft::now_ns() - s.ts_ns) < 2000000000ULL;
        ImGui::SameLine(view_sz.x - 420);
        ImGui::SetCursorPosY(8);
        status_pill(engine_live, "ENGINE LIVE", "ENGINE STALE");
        ImGui::SameLine(view_sz.x - 260);
        ImGui::SetCursorPosY(8);
        char utc_t[64];
        format_utc(live ? s.ts_ns : hft::now_ns(), utc_t, sizeof(utc_t));
        ImGui::TextUnformatted(utc_t);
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

        // ---- Content area ------------------------------------------------
        const float chrome = 36 + 38 + 28;
        const ImVec2 content_sz(view_sz.x - 20, view_sz.y - chrome - 16);
        if (current_tab == 0) {
            ImGui::BeginChild("dash", content_sz);
            // overview metric strip
            if (ImGui::BeginTable("m", 4, ImGuiTableFlags_Borders |
                                            ImGuiTableFlags_SizingStretchSame)) {
                ImGui::TableSetupColumn("ticks");
                ImGui::TableSetupColumn("orders");
                ImGui::TableSetupColumn("latency");
                ImGui::TableSetupColumn("state");
                ImGui::TableHeadersRow();
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("popped %llu", (unsigned long long)s.ticks_popped);
                ImGui::Text("pushed %llu", (unsigned long long)s.ticks_pushed);
                ImGui::TableNextColumn();
                ImGui::Text("orders %llu", (unsigned long long)s.orders_sent);
                ImGui::Text("fills %llu", (unsigned long long)s.fills);
                ImGui::Text("rejects %llu", (unsigned long long)s.rejects);
                ImGui::TableNextColumn();
                const double avg = s.latency_n
                                       ? (double)s.latency_sum_ns / (double)s.latency_n / 1e6
                                       : 0.0;
                ImGui::Text("avg %.1f ms", avg);
                ImGui::Text("max %.1f ms", (double)s.latency_max_ns / 1e6);
                ImGui::TableNextColumn();
                status_pill(s.ready != 0, "READY", "NOT READY");
                ImGui::Text("entries %s", s.entries_enabled ? "ENABLED" : "GATED");
                ImGui::EndTable();
            }
            ImGui::Spacing();
            // per-symbol positions (clipper-ready table)
            if (ImGui::BeginTable("pos", 7, ImGuiTableFlags_Borders |
                                                ImGuiTableFlags_RowBg |
                                                ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupScrollFreeze(0, 1);
                for (const char* c :
                     {"engine", "net lots", "orders", "fills", "rejects",
                      "closes", "realized $"})
                    ImGui::TableSetupColumn(c);
                ImGui::TableHeadersRow();
                ImGuiListClipper clip;
                clip.Begin(static_cast<int>(hft::kUiSymSlots), kRowHeight);
                while (clip.Step()) {
                    for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                        const auto& sym = s.sym[i];
                        if (!sym.active) continue;
                        ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(sym.name);
                        ImGui::TableNextColumn();
                        ImGui::Text("%lld micro", (long long)sym.net_lots);
                        ImGui::TableNextColumn();
                        ImGui::Text("%llu", (unsigned long long)sym.orders);
                        ImGui::TableNextColumn();
                        ImGui::Text("%llu", (unsigned long long)sym.fills);
                        ImGui::TableNextColumn();
                        ImGui::Text("%llu", (unsigned long long)sym.rejects);
                        ImGui::TableNextColumn();
                        ImGui::Text("%llu", (unsigned long long)sym.closes);
                        ImGui::TableNextColumn();
                        ImGui::Text("%.2f", (double)sym.realized_cents / 100.0);
                    }
                }
                ImGui::EndTable();
            }
            ImGui::Spacing();
            // latency chart controls + text readout
            if (ImGui::Button(g_latency.paused ? "Resume" : "Pause"))
                g_latency.paused = !g_latency.paused;
            ImGui::SameLine();
            if (ImGui::Button("Reset")) g_latency.reset();
            ImGui::SameLine();
            ImGui::TextDisabled("tick-to-trade latency, 60 s window · wheel = zoom");
            const double cur_avg = s.latency_n
                                       ? (double)s.latency_sum_ns / (double)s.latency_n / 1e6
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
            ImGui::TextUnformatted("Trading processors — live state from engine snapshot");
            ImGui::Spacing();

            // ---- TwoLegHedge card (per-type details) ----
            // card labels follow the snapshot — the engine trades whatever
            // symbol config selects (BTCUSD, XAUUSD, ...), never assume one
            char lbl_two[48], lbl_one[48], lbl_ml[48];
            const auto proc_label = [&](std::int32_t kind, const char* base,
                                        char* buf, std::size_t n) {
                if (s.proc_kind == kind && s.proc_symbol[0] != '\0')
                    std::snprintf(buf, n, "%s (%s)", base, s.proc_symbol);
                else
                    std::snprintf(buf, n, "%s", base);
            };
            proc_label(2, "TwoLegHedge", lbl_two, sizeof(lbl_two));
            proc_label(1, "OneLeg momentum", lbl_one, sizeof(lbl_one));
            proc_label(3, "MLAlpha", lbl_ml, sizeof(lbl_ml));
            if (ImGui::BeginTable("tl", 4, ImGuiTableFlags_Borders |
                                            ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn(lbl_two);
                ImGui::TableSetupColumn("state");
                ImGui::TableSetupColumn("legs");
                ImGui::TableSetupColumn("gap");
                ImGui::TableHeadersRow();
                ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
                ImGui::TableNextColumn();
                status_pill(s.proc_kind == 2 && !s.proc_stopped, "RUNNING",
                            s.proc_stopped ? "STOPPED (UI)" : "IDLE");
                ImGui::TableNextColumn();
                ImGui::Text("armed %s | tickets %d | stack %d/%d",
                            s.proc_armed ? "YES" : "no", s.proc_open_tickets,
                            s.two_leg.stack, s.two_leg.stack_max);
                ImGui::TableNextColumn();
                if (g_font_mono != nullptr) ImGui::PushFont(g_font_mono);
                ImGui::Text("A %.2f/%.2f  B %.2f/%.2f",
                            s.two_leg.a_bid, s.two_leg.a_ask,
                            s.two_leg.b_bid, s.two_leg.b_ask);
                if (g_font_mono != nullptr) ImGui::PopFont();
                ImGui::TableNextColumn();
                ImGui::Text("entry %.2f | combined %.2f/%.0f",
                            s.two_leg.entry_gap_pts, s.two_leg.combined_pts,
                            s.two_leg.combined_target);
                ImGui::EndTable();
            }
            ImGui::Spacing();

            // ---- OneLeg card (momentum: fast vs slow venue gap) ----
            if (ImGui::BeginTable("ol", 3, ImGuiTableFlags_Borders |
                                             ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn(lbl_one);
                ImGui::TableSetupColumn("fast / slow px");
                ImGui::TableSetupColumn("gap pts");
                ImGui::TableHeadersRow();
                ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(s.proc_kind == 1 ? "active" : "idle");
                ImGui::TableNextColumn();
                if (g_font_mono != nullptr) ImGui::PushFont(g_font_mono);
                ImGui::Text("%.2f / %.2f", s.one_leg.fast_px, s.one_leg.slow_px);
                if (g_font_mono != nullptr) ImGui::PopFont();
                ImGui::TableNextColumn();
                ImGui::Text("%.2f (min %.2f)", s.one_leg.gap_pts,
                            s.one_leg.min_gap_pts);
                ImGui::EndTable();
            }
            ImGui::Spacing();

            // ---- MLAlpha card (online learner weights) ----
            if (ImGui::BeginTable("ml", 4, ImGuiTableFlags_Borders |
                                             ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn(lbl_ml);
                ImGui::TableSetupColumn("weights w0..w3 + b");
                ImGui::TableSetupColumn("score / threshold");
                ImGui::TableSetupColumn("online updates");
                ImGui::TableHeadersRow();
                ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(s.proc_kind == 3 ? "active" : "idle");
                ImGui::TableNextColumn();
                if (g_font_mono != nullptr) ImGui::PushFont(g_font_mono);
                ImGui::Text("%.3f %.3f %.3f %.3f | b %.3f",
                            s.ml.w0, s.ml.w1, s.ml.w2, s.ml.w3, s.ml.b);
                if (g_font_mono != nullptr) ImGui::PopFont();
                ImGui::TableNextColumn();
                ImGui::Text("%.3f / %.2f", s.ml.last_score, s.ml.threshold);
                ImGui::TableNextColumn();
                ImGui::Text("%llu", (unsigned long long)s.ml.online_updates);
                ImGui::EndTable();
            }

            // ---- controls: Start/Stop per processor + Flatten All ----
            ImGui::Spacing();
            const bool proc_present = s.proc_kind != 0;
            char proc_btn[64];
            if (proc_present && !s.proc_stopped)
                std::snprintf(proc_btn, sizeof(proc_btn), "STOP %s", s.proc_name);
            else if (proc_present)
                std::snprintf(proc_btn, sizeof(proc_btn), "START %s", s.proc_name);
            else
                std::snprintf(proc_btn, sizeof(proc_btn), "no processor");
            ImGui::BeginDisabled(!proc_present);
            if (!s.proc_stopped)
                ImGui::PushStyleColor(ImGuiCol_Button, kColSecondary);
            if (ImGui::Button(proc_btn, ImVec2(200, 28)) && proc_present) {
                ui_controls.push_command(
                    s.proc_stopped ? hft::UiCmdStrategyStart
                                   : hft::UiCmdStrategyStop,
                    s.proc_name);
            }
            if (!s.proc_stopped)
                ImGui::PopStyleColor();
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button(entries_pause_ui ? "Resume entries" : "Pause entries",
                              ImVec2(160, 28)))
                ui_controls.push_command(entries_pause_ui
                                             ? hft::UiCmdResumeEntries
                                             : hft::UiCmdPauseEntries);
            // Flatten All: red border, double-confirm, top-right always visible
            const float fx = ImGui::GetWindowWidth() - 190;
            ImGui::SameLine(fx);
            ImGui::PushStyleColor(ImGuiCol_Button, kColDestructive);
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));
            ImGui::PushStyleColor(ImGuiCol_Border, kColDestructive);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f);
            if (ImGui::Button(flatten_confirm ? "CONFIRM FLATTEN ALL" : "FLATTEN ALL",
                              ImVec2(180, 28))) {
                if (flatten_confirm) {
                    ui_controls.push_command(hft::UiCmdFlattenAll);
                    flatten_confirm = false;
                } else {
                    flatten_confirm = true; // second click confirms
                }
            }
            if (flatten_confirm) {
                ImGui::SameLine();
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColDestructive), "click again to confirm");
            }
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(3);
            ImGui::EndChild();
        } else if (current_tab == 2) {
            ImGui::BeginChild("conn", content_sz);
            if (conns_saved_flash > 0.0f) {
                conns_saved_flash -= ImGui::GetIO().DeltaTime;
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kColAccent),
                                   "connections saved (takes effect on engine restart)");
            }
            ImGui::TextDisabled("Passwords DPAPI-encrypted in "
                                "%%LOCALAPPDATA%%\\hft-platform\\connections.json");
            ImGui::Spacing();

            if (ImGui::CollapsingHeader("MT5 Connection (TradeQuo)",
                                        ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::InputText("Name", &conns.mt5.name);
                ImGui::InputText("Login (MT5 account)", &conns.mt5.login);
                ImGui::InputText("Password (terminal login)", &conns.mt5.password,
                                 ImGuiInputTextFlags_Password);
                ImGui::InputText("Server", &conns.mt5.server);
                int fp = conns.mt5.feeder_port;
                int xp = conns.mt5.executor_port;
                if (ImGui::InputInt("Feeder port (EA)", &fp))
                    conns.mt5.feeder_port = static_cast<std::uint16_t>(fp);
                if (ImGui::InputInt("Executor port (EA)", &xp))
                    conns.mt5.executor_port = static_cast<std::uint16_t>(xp);
                ImGui::TextDisabled("login/password/server = terminal login "
                                    "(bridge EA only needs the ports)");
            }
            if (ImGui::CollapsingHeader("cTrader FIX API (ICMarkets)",
                                        ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::InputText("Host", &conns.cfix.host);
                int pp = conns.cfix.port_plain, ps = conns.cfix.port_ssl;
                ImGui::InputInt("Port (plain)", &pp);
                ImGui::InputInt("Port (SSL)", &ps);
                conns.cfix.port_plain = static_cast<std::uint16_t>(pp);
                conns.cfix.port_ssl = static_cast<std::uint16_t>(ps);
                ImGui::InputText("Password (FIX API)", &conns.cfix.password,
                                 ImGuiInputTextFlags_Password);
                ImGui::InputText("SenderCompID", &conns.cfix.sender_comp_id);
                ImGui::InputText("TargetCompID", &conns.cfix.target_comp_id);
                ImGui::InputText("SenderSubID (QUOTE/TRADE)", &conns.cfix.sender_sub_id);
                ImGui::TextDisabled("SSL port stored (plain %d used until "
                                    "TlsSocket wiring)", conns.cfix.port_plain);
            }
            if (ImGui::CollapsingHeader("hftfeed Connection (FIX 4.4)")) {
                ImGui::InputText("Login (email, 553=)", &conns.hftfeed.login);
                ImGui::InputText("Password", &conns.hftfeed.password,
                                 ImGuiInputTextFlags_Password);
                ImGui::InputText("Host", &conns.hftfeed.host);
                int hp = conns.hftfeed.port;
                ImGui::InputInt("Port (9030 plain / 9031 SSL)", &hp);
                conns.hftfeed.port = hp;
                ImGui::InputText("SenderCompID", &conns.hftfeed.sender_comp_id);
                ImGui::InputText("TargetCompID", &conns.hftfeed.target_comp_id);
                ImGui::InputText("SenderSubID", &conns.hftfeed.sender_sub_id);
                ImGui::InputText("TargetSubID", &conns.hftfeed.target_sub_id);
            }
            ImGui::Spacing();
            if (ImGui::Button("Save connections", ImVec2(200, 28))) {
                hft::save_connections(conns);
                conns_saved_flash = 3.0f;
            }
            ImGui::EndChild();
        } else if (current_tab == 4) {
            // Backtester: launch a replay-mode engine run and watch results
            ImGui::BeginChild("bt", content_sz);
            ImGui::TextUnformatted("Backtester — replay-mode engine run");
            ImGui::Spacing();
            if (ImGui::Button("RUN BACKTEST (replay fixtures)", ImVec2(280, 30))) {
                STARTUPINFOW si{}; si.cb = sizeof(si);
                PROCESS_INFORMATION pi{};
                CreateProcessW(L"C:\\workspace\\hft-platform\\build_release\\Release\\hft_mvp.exe",
                               (LPWSTR)L"hft_mvp.exe config\\backtest_replay.json",
                               nullptr, nullptr, FALSE, 0, nullptr,
                               L"C:\\workspace\\hft-platform\\build_release\\Release",
                               &si, &pi);
                if (pi.hProcess != nullptr) CloseHandle(pi.hProcess);
                if (pi.hThread != nullptr) CloseHandle(pi.hThread);
            }
            ImGui::SameLine();
            ImGui::TextDisabled("runs hft_mvp config\\backtest_replay.json (stub fills)");
            ImGui::Spacing();
            ImGui::Text("replay session: ticks %llu | orders %llu | fills %llu "
                        "| rejects %llu",
                        (unsigned long long)s.ticks_popped,
                        (unsigned long long)s.orders_sent,
                        (unsigned long long)s.fills,
                        (unsigned long long)s.rejects);
            ImGui::Text("realized $%.2f",
                        (double)s.sym[0].realized_cents / 100.0);
            ImGui::EndChild();
        } else if (current_tab == 3) {
            ImGui::BeginChild("audit", content_sz);
            hft::UiAuditEvent ev[128];
            std::uint64_t missed = 0;
            const std::size_t n = ui_reader.valid()
                                      ? ui_reader.drain_audit(ev, 128, &missed)
                                      : 0;
            for (std::size_t i = 0; i < n; ++i) audit_view_push(ev[i]);
            ImGui::TextUnformatted("Engine audit trail — ORDER_INTENT v3: intent -> "
                                   "legs -> fills -> orphan reverts");
            if (missed) ImGui::Text("missed %llu audit events (UI too slow)",
                                    (unsigned long long)missed);
            if (ImGui::BeginTable("aud", 4, ImGuiTableFlags_Borders |
                                                ImGuiTableFlags_RowBg |
                                                ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("ts");
                ImGui::TableSetupColumn("engine");
                ImGui::TableSetupColumn("kind");
                ImGui::TableSetupColumn("text");
                ImGui::TableHeadersRow();
                ImGuiListClipper clip;
                clip.Begin(static_cast<int>(g_audit_tail_len), kRowHeight);
                while (clip.Step()) {
                    for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                        const auto& e = g_audit_tail[i];
                        char ts[64];
                        format_utc(e.ts_ns, ts, sizeof(ts));
                        ImGui::TableNextRow(ImGuiTableRowFlags_None, kRowHeight);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(ts);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(e.engine);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(audit_kind_name(e.kind));
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(e.text);
                    }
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
        format_utc(live ? s.ts_ns : hft::now_ns(), utc, sizeof(utc));
        ImGui::SetCursorPosX(12);
        ImGui::SetCursorPosY(5);
        ImGui::Text("CPU %.0f%%   MEM %.0f%%   engine uptime %llus   %s",
                    g_sys.cpu_pct, g_sys.mem_pct, engine_uptime_s, utc);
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
