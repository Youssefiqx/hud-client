// Kuro Client: HUD (FPS / CPS / Ping) with a module-card menu for Minecraft Bedrock on Windows.
// Hooks IDXGISwapChain::Present, so it does not depend on game version offsets.
// Display only. No game memory is read or written.
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <cfloat>
#include <cmath>
#include <deque>
#include <string>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx11.h"

// Host used for the ping number. Change it and rebuild if you play elsewhere.
static const char* PING_HOST = "play.cubecraft.net";

using PresentFn = HRESULT(__stdcall*)(IDXGISwapChain*, UINT, UINT);
static PresentFn oPresent = nullptr;
static bool g_init = false;
static ID3D11Device* g_dev = nullptr;
static ID3D11DeviceContext* g_ctx = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static std::atomic<int> g_ping{-1};
static std::atomic<bool> g_run{true};

using Clock = std::chrono::steady_clock;
static Clock::time_point g_last;
static std::deque<Clock::time_point> g_frames, g_lmb, g_rmb;
static bool g_lDown = false, g_rDown = false;

static void LogLine(const char* s) {
    char path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, path)) return;
    strcat(path, "hud_log.txt");
    FILE* f = fopen(path, "a");
    if (f) { fprintf(f, "%s\n", s); fclose(f); }
}

static void Trim(std::deque<Clock::time_point>& d, Clock::time_point now) {
    while (!d.empty() && now - d.front() > std::chrono::seconds(1)) d.pop_front();
}

static DWORD WINAPI PingThread(LPVOID) {
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    while (g_run) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        int ms = -1;
        if (getaddrinfo(PING_HOST, nullptr, &hints, &res) == 0 && res) {
            IPAddr ip = ((sockaddr_in*)res->ai_addr)->sin_addr.S_un.S_addr;
            freeaddrinfo(res);
            HANDLE h = IcmpCreateFile();
            if (h != INVALID_HANDLE_VALUE) {
                char data[8] = "ping";
                char reply[sizeof(ICMP_ECHO_REPLY) + 32];
                DWORD n = IcmpSendEcho(h, ip, data, sizeof(data), nullptr, reply, sizeof(reply), 1500);
                if (n > 0) ms = (int)((ICMP_ECHO_REPLY*)reply)->RoundTripTime;
                IcmpCloseHandle(h);
            }
        }
        g_ping = ms;
        for (int i = 0; i < 20 && g_run; i++) Sleep(100);
    }
    WSACleanup();
    return 0;
}

static void MakeRtv(IDXGISwapChain* sc) {
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) && bb) {
        g_dev->CreateRenderTargetView(bb, nullptr, &g_rtv);
        bb->Release();
    }
}

// ======================= Kuro Client settings =======================
static const int NMOD = 3;
static const char* MOD_NAME[NMOD] = {"FPS", "CPS", "Ping"};
static const char* MOD_DESC[NMOD] = {"Shows frames per second", "Clicks per second", "Server latency"};

struct Mod {
    bool en = true;
    float scale = 1.0f, alpha = 0.75f, rounding = 8.0f, border = 2.0f;
    float text[3] = {0.922f, 0.902f, 1.0f};   // #EBE6FF
    float bg[3] = {0.133f, 0.102f, 0.243f};   // #221A3E
    float bd[3] = {0.620f, 0.549f, 1.0f};     // #9E8CFF
    bool showBg = true, showBd = true;
    float x = 10, y = 10;
};
struct Settings {
    Mod m[NMOD];
    int theme = 0;                              // 0 Ice Purple, 1 Frost, 2 Violet, 3 Rose, 4 Custom
    float custom[3] = {0.62f, 0.55f, 1.0f};
    Settings() { m[0].y = 10; m[1].y = 50; m[2].y = 90; }
};
static Settings S;
static bool g_menu = false, g_rshiftDown = false;
static int g_page = -1;          // -1 = module grid, else module index
static bool g_posDirty = false;  // force HUD positions to be re-applied
static HWND g_hwnd = nullptr;
static WNDPROC g_oldWndProc = nullptr;

static const char* THEME_NAME[5] = {"Ice Purple", "Frost", "Violet", "Rose", "Custom"};
static const float THEME_RGB[4][3] = {
    {0.62f, 0.55f, 1.00f}, {0.59f, 0.82f, 1.00f}, {0.73f, 0.40f, 1.00f}, {1.00f, 0.54f, 0.77f}};
static const float* Accent() { return S.theme >= 0 && S.theme < 4 ? THEME_RGB[S.theme] : S.custom; }

static std::string SettingsPath() {
    char p[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, p)) return "";
    return std::string(p) + "kuro_settings.txt";
}
static void SaveSettings() {
    std::string p = SettingsPath(); if (p.empty()) return;
    FILE* f = fopen(p.c_str(), "w"); if (!f) return;
    fprintf(f, "theme %d %f %f %f\n", S.theme, S.custom[0], S.custom[1], S.custom[2]);
    for (int i = 0; i < NMOD; i++) {
        const Mod& m = S.m[i];
        fprintf(f, "mod %d %d %f %f %f %f %d %d %f %f %f %f %f %f %f %f %f %f %f\n", i, m.en, m.scale, m.alpha, m.rounding,
            m.border, m.showBg, m.showBd, m.x, m.y, m.text[0], m.text[1], m.text[2], m.bg[0], m.bg[1], m.bg[2],
            m.bd[0], m.bd[1], m.bd[2]);
    }
    fclose(f);
}
static float Clamp(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
static void LoadSettings() {
    std::string p = SettingsPath(); if (p.empty()) return;
    FILE* f = fopen(p.c_str(), "r"); if (!f) return;
    Settings t; char line[512];
    while (fgets(line, sizeof(line), f)) {
        int th; float a, b, c;
        if (sscanf(line, "theme %d %f %f %f", &th, &a, &b, &c) == 4) {
            if (th >= 0 && th <= 4) t.theme = th;
            t.custom[0] = Clamp(a, 0, 1); t.custom[1] = Clamp(b, 0, 1); t.custom[2] = Clamp(c, 0, 1);
            continue;
        }
        int i, en, sb, sd; Mod m;
        if (sscanf(line, "mod %d %d %f %f %f %f %d %d %f %f %f %f %f %f %f %f %f %f %f", &i, &en, &m.scale, &m.alpha,
                &m.rounding, &m.border, &sb, &sd, &m.x, &m.y, &m.text[0], &m.text[1], &m.text[2], &m.bg[0], &m.bg[1],
                &m.bg[2], &m.bd[0], &m.bd[1], &m.bd[2]) == 19 && i >= 0 && i < NMOD) {
            m.en = en != 0; m.showBg = sb != 0; m.showBd = sd != 0;
            m.scale = Clamp(m.scale, 0.5f, 3.f); m.alpha = Clamp(m.alpha, 0, 1);
            m.rounding = Clamp(m.rounding, 0, 20); m.border = Clamp(m.border, 0, 6);
            m.x = Clamp(m.x, 0, 8000); m.y = Clamp(m.y, 0, 8000);
            for (int k = 0; k < 3; k++) { m.text[k] = Clamp(m.text[k], 0, 1); m.bg[k] = Clamp(m.bg[k], 0, 1); m.bd[k] = Clamp(m.bd[k], 0, 1); }
            t.m[i] = m;
        }
    }
    fclose(f);
    S = t;
}

// While the menu is open and the mouse is over it, keep mouse clicks away from the game.
static LRESULT CALLBACK KuroWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (g_menu && g_init && ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse) {
        switch (m) {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
            return 0;
        }
    }
    return CallWindowProcW(g_oldWndProc, h, m, w, l);
}

// ======================= helpers =======================
static ImU32 C32(const float* c, float a = 1.f) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c[0], c[1], c[2], a)); }
static ImVec4 V4(const float* c, float a = 1.f) { return ImVec4(c[0], c[1], c[2], a); }
static ImVec4 Mix(const float* a, const float* b, float t) {
    return ImVec4(a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t, 1.f);
}
static const float MENU_BG[3] = {0.07f, 0.06f, 0.13f};
static const float TITLE_BLUE[3] = {0.75f, 0.88f, 1.0f};

static void ApplyTheme() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 12; st.FrameRounding = 6; st.GrabRounding = 6; st.ChildRounding = 10; st.PopupRounding = 6;
    st.WindowBorderSize = 1; st.FrameBorderSize = 0; st.ChildBorderSize = 0;
    st.WindowPadding = ImVec2(16, 12); st.ItemSpacing = ImVec2(10, 8); st.GrabMinSize = 14;
    const float* A = Accent(); const float* B = MENU_BG;
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = ImVec4(0.93f, 0.91f, 1.0f, 1.0f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.60f, 0.58f, 0.75f, 1.0f);
    c[ImGuiCol_WindowBg] = V4(B, 0.97f);
    c[ImGuiCol_ChildBg] = Mix(B, A, 0.14f);
    c[ImGuiCol_Border] = V4(A, 0.85f);
    c[ImGuiCol_TitleBg] = Mix(B, A, 0.28f);
    c[ImGuiCol_TitleBgActive] = Mix(B, A, 0.28f);
    c[ImGuiCol_TitleBgCollapsed] = Mix(B, A, 0.28f);
    c[ImGuiCol_FrameBg] = Mix(B, A, 0.22f);
    c[ImGuiCol_FrameBgHovered] = Mix(B, A, 0.32f);
    c[ImGuiCol_FrameBgActive] = Mix(B, A, 0.42f);
    c[ImGuiCol_CheckMark] = V4(A);
    c[ImGuiCol_SliderGrab] = ImVec4(1, 1, 1, 1);
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.9f, 0.9f, 1, 1);
    c[ImGuiCol_Button] = Mix(B, A, 0.30f);
    c[ImGuiCol_ButtonHovered] = Mix(B, A, 0.50f);
    c[ImGuiCol_ButtonActive] = V4(A);
    c[ImGuiCol_Separator] = V4(A, 0.35f);
    c[ImGuiCol_ScrollbarBg] = V4(B, 0.0f);
}

// Pill toggle drawn at an absolute screen position. Returns true when clicked.
static bool Toggle(const char* id, bool* v, ImVec2 pos) {
    ImVec2 saved = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton(id, ImVec2(44, 22));
    bool clicked = ImGui::IsItemClicked(0);
    if (clicked) *v = !*v;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float* A = Accent();
    ImU32 bg = *v ? C32(A) : ImGui::ColorConvertFloat4ToU32(ImVec4(0.30f, 0.27f, 0.42f, 1));
    dl->AddRectFilled(pos, ImVec2(pos.x + 44, pos.y + 22), bg, 11);
    float kx = *v ? pos.x + 44 - 11 : pos.x + 11;
    dl->AddCircleFilled(ImVec2(kx, pos.y + 11), 8, IM_COL32(255, 255, 255, 255));
    ImGui::SetCursorScreenPos(saved);
    return clicked;
}

static void HudText(int i, char* buf, size_t n) {
    if (i == 0) snprintf(buf, n, "FPS: %d", (int)g_frames.size());
    else if (i == 1) snprintf(buf, n, "CPS: %d | %d", (int)g_lmb.size(), (int)g_rmb.size());
    else { int p = g_ping.load(); if (p >= 0) snprintf(buf, n, "Ping: %d ms", p); else snprintf(buf, n, "Ping: --"); }
}

static bool Card(const char* id, int i, ImVec2 size) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool soon = (i < 0);
    ImGui::SetNextItemAllowOverlap();
    bool clicked = ImGui::InvisibleButton(id, size) && !soon;
    bool hov = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float* A = Accent();
    ImVec4 cardv = Mix(MENU_BG, A, hov && !soon ? 0.22f : 0.14f);
    ImU32 card = ImGui::ColorConvertFloat4ToU32(cardv);
    bool en = soon ? false : S.m[i].en;
    ImU32 border = C32(A, soon ? 0.25f : (en ? 1.0f : 0.45f));
    dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), card, 10);
    dl->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), border, 10, 0, 2);
    ImFont* f = ImGui::GetFont();
    float fs = ImGui::GetFontSize();
    ImU32 titleCol = soon ? C32(A, 0.5f) : C32(TITLE_BLUE);
    ImU32 grey = ImGui::ColorConvertFloat4ToU32(ImVec4(0.62f, 0.60f, 0.78f, soon ? 0.6f : 1.f));
    dl->AddText(f, fs * 1.45f, ImVec2(p.x + 14, p.y + 12), titleCol, soon ? "More soon" : MOD_NAME[i]);
    dl->AddText(ImVec2(p.x + 14, p.y + 12 + fs * 1.45f + 4), grey, soon ? "Coming later" : MOD_DESC[i]);
    ImVec2 b0(p.x + 14, p.y + 78), b1(p.x + size.x - 14, p.y + 78 + 44);
    dl->AddRectFilled(b0, b1, ImGui::ColorConvertFloat4ToU32(Mix(MENU_BG, A, soon ? 0.08f : 0.28f)), 8);
    if (!soon) {
        char t[48], pv[64]; HudText(i, t, sizeof(t));
        snprintf(pv, sizeof(pv), "Preview: %s", strchr(t, ':') ? strchr(t, ':') + 2 : t);
        ImVec2 ts = ImGui::CalcTextSize(pv);
        dl->AddText(ImVec2((b0.x + b1.x - ts.x) / 2, (b0.y + b1.y - ts.y) / 2), IM_COL32(235, 230, 255, 255), pv);
        dl->AddText(ImVec2(p.x + 14, p.y + size.y - 30), IM_COL32(235, 230, 255, 255), "Enabled");
        char tid[32]; snprintf(tid, sizeof(tid), "%s_t", id);
        Toggle(tid, &S.m[i].en, ImVec2(p.x + size.x - 14 - 44, p.y + size.y - 34));
    } else {
        ImVec2 ts = ImGui::CalcTextSize("+");
        dl->AddText(f, fs * 1.8f, ImVec2(p.x + (size.x - ts.x) / 2 - 2, p.y + size.y - 40), C32(A, 0.5f), "+");
    }
    return clicked;
}

static void ResetPositions() {
    Settings d;
    for (int i = 0; i < NMOD; i++) { S.m[i].x = d.m[i].x; S.m[i].y = d.m[i].y; }
    g_posDirty = true;
}

static void MenuGrid() {
    ImGui::SetWindowFontScale(1.2f);
    ImGui::TextColored(V4(TITLE_BLUE), "Modules");
    ImGui::SetWindowFontScale(1.0f);
    float avail = ImGui::GetContentRegionAvail().x, gap = 12.f;
    float cw = (avail - 3 * gap) / 4.f, ch = 170.f;
    ImVec2 o = ImGui::GetCursorScreenPos();
    for (int i = 0; i < 4; i++) {
        ImGui::SetCursorScreenPos(ImVec2(o.x + i * (cw + gap), o.y));
        ImGui::PushID(i);
        char id[16]; snprintf(id, sizeof(id), "card%d", i);
        if (Card(id, i < NMOD ? i : -1, ImVec2(cw, ch))) g_page = i;
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(o);
    ImGui::Dummy(ImVec2(avail, ch));
    ImGui::TextDisabled("Click a card to open its settings. Drag the HUD boxes on screen to move them.");

    // Theme panel
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 12));
    ImGui::BeginChild("theme", ImVec2(0, S.theme == 4 ? 140.f : 104.f), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::TextColored(V4(TITLE_BLUE), "Theme");
    float aw = ImGui::GetContentRegionAvail().x, tg = 10.f;
    float bw = (aw - 4 * tg) / 5.f;
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int j = 0; j < 5; j++) {
        ImVec2 a(p0.x + j * (bw + tg), p0.y), b(a.x + bw, a.y + 34);
        ImGui::SetCursorScreenPos(a);
        char id[16]; snprintf(id, sizeof(id), "th%d", j);
        if (ImGui::InvisibleButton(id, ImVec2(bw, 34))) S.theme = j;
        if (j < 4) dl->AddRectFilled(a, b, C32(THEME_RGB[j]), 8);
        else {
            ImU32 cols[6] = {IM_COL32(255, 120, 120, 255), IM_COL32(255, 235, 120, 255), IM_COL32(120, 255, 140, 255),
                IM_COL32(120, 235, 255, 255), IM_COL32(150, 130, 255, 255), IM_COL32(255, 120, 220, 255)};
            float sw = bw / 5.f;
            for (int k = 0; k < 5; k++)
                dl->AddRectFilledMultiColor(ImVec2(a.x + k * sw, a.y), ImVec2(a.x + (k + 1) * sw, b.y), cols[k], cols[k + 1], cols[k + 1], cols[k]);
        }
        ImVec2 ts = ImGui::CalcTextSize(THEME_NAME[j]);
        dl->AddText(ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), IM_COL32(20, 14, 40, 255), THEME_NAME[j]);
        if (S.theme == j) dl->AddRect(a, b, IM_COL32(255, 255, 255, 255), 8, 0, 2);
    }
    ImGui::SetCursorScreenPos(p0);
    ImGui::Dummy(ImVec2(aw, 34));
    if (S.theme == 4) {
        ImGui::SetNextItemWidth(220);
        ImGui::ColorEdit3("Custom accent", S.custom, ImGuiColorEditFlags_NoInputs);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::Spacing();
    if (ImGui::Button("Reset All", ImVec2(150, 40))) { Settings d; S = d; g_posDirty = true; }
    ImGui::SameLine();
    if (ImGui::Button("Reset Pos", ImVec2(150, 40))) ResetPositions();
}

static void MenuModule(int i) {
    static int sel = 0;  // 0 text, 1 background, 2 border
    Mod& m = S.m[i];
    const float* A = Accent();
    if (ImGui::Button("< Back", ImVec2(100, 32))) { g_page = -1; return; }
    ImGui::SameLine();
    ImGui::SetWindowFontScale(1.3f);
    ImGui::TextColored(V4(TITLE_BLUE), "%s settings", MOD_NAME[i]);
    ImGui::SetWindowFontScale(1.0f);
    float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    ImVec2 rowPos = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddText(ImVec2(right - 44 - 70, rowPos.y + 4), IM_COL32(235, 230, 255, 255), "Enabled");
    Toggle("en", &m.en, ImVec2(right - 44, rowPos.y + 2));
    ImGui::Spacing();

    float avail = ImGui::GetContentRegionAvail().x;
    float lw = avail * 0.57f, ph = ImGui::GetContentRegionAvail().y - 4.f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 12));
    ImGui::BeginChild("left", ImVec2(lw, ph), ImGuiChildFlags_AlwaysUseWindowPadding);
    auto label = [](const char* t) { ImGui::AlignTextToFramePadding(); ImGui::Text("%s", t); ImGui::SameLine(130); ImGui::SetNextItemWidth(-1); };
    label("Text scale"); ImGui::SliderFloat("##sc", &m.scale, 0.5f, 3.0f, "%.1fx");
    label("Translucency");
    { int pct = (int)(m.alpha * 100.f + 0.5f); if (ImGui::SliderInt("##al", &pct, 0, 100, "%d%%")) m.alpha = pct / 100.f; }
    label("Rounding"); ImGui::SliderFloat("##ro", &m.rounding, 0.f, 20.f, "%.0f px");
    label("Border width"); ImGui::SliderFloat("##bw", &m.border, 0.f, 6.f, "%.0f px");
    ImGui::Spacing();
    float* cols[3] = {m.text, m.bg, m.bd};
    const char* names[3] = {"Text color", "Background", "Border color"};
    for (int k = 0; k < 3; k++) {
        ImGui::PushID(k);
        ImGui::AlignTextToFramePadding(); ImGui::Text("%s", names[k]); ImGui::SameLine(130);
        if (ImGui::ColorButton("##c", V4(cols[k]), ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoAlpha, ImVec2(50, 24))) sel = k;
        if (sel == k) {
            ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRect(a, b, IM_COL32(255, 255, 255, 255), 4, 0, 2);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("#%02X%02X%02X", (int)(cols[k][0] * 255.f + 0.5f), (int)(cols[k][1] * 255.f + 0.5f), (int)(cols[k][2] * 255.f + 0.5f));
        ImGui::PopID();
    }
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding(); ImGui::Text("Show background"); ImGui::SameLine(190);
    { ImVec2 pp = ImGui::GetCursorScreenPos(); Toggle("sb", &m.showBg, ImVec2(pp.x, pp.y + 2)); ImGui::Dummy(ImVec2(44, 26)); }
    ImGui::AlignTextToFramePadding(); ImGui::Text("Show border"); ImGui::SameLine(190);
    { ImVec2 pp = ImGui::GetCursorScreenPos(); Toggle("sd", &m.showBd, ImVec2(pp.x, pp.y + 2)); ImGui::Dummy(ImVec2(44, 26)); }
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("right", ImVec2(0, ph), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::TextColored(V4(TITLE_BLUE), "Color picker: %s", names[sel]);
    float* cur = cols[sel];
    ImGui::SetNextItemWidth(190);
    ImGui::ColorPicker3("##pick", cur, ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoSmallPreview |
        ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_PickerHueBar);
    ImGui::TextDisabled("Hex  #%02X%02X%02X", (int)(cur[0] * 255.f + 0.5f), (int)(cur[1] * 255.f + 0.5f), (int)(cur[2] * 255.f + 0.5f));
    ImGui::Text("Presets");
    {
        const float presets[5][3] = {{0.62f, 0.55f, 1.f}, {0.59f, 0.82f, 1.f}, {0.73f, 0.40f, 1.f}, {1.f, 0.54f, 0.77f}, {1.f, 1.f, 1.f}};
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (int k = 0; k < 5; k++) {
            ImVec2 a(p0.x + k * 36, p0.y);
            ImGui::SetCursorScreenPos(a);
            char id[16]; snprintf(id, sizeof(id), "pr%d", k);
            if (ImGui::InvisibleButton(id, ImVec2(28, 28))) { cur[0] = presets[k][0]; cur[1] = presets[k][1]; cur[2] = presets[k][2]; }
            dl->AddCircleFilled(ImVec2(a.x + 14, a.y + 14), 13, C32(presets[k]));
        }
        ImGui::SetCursorScreenPos(p0);
        ImGui::Dummy(ImVec2(5 * 36, 30));
    }
    ImGui::Text("Preview");
    {
        char t[48]; HudText(i, t, sizeof(t));
        ImFont* f = ImGui::GetFont();
        float fs = ImGui::GetFontSize() * m.scale;
        ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, 0.f, t);
        ImVec2 a = ImGui::GetCursorScreenPos();
        ImVec2 b(a.x + ts.x + 24, a.y + ts.y + 16);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (m.showBg) dl->AddRectFilled(a, b, C32(m.bg, m.alpha), m.rounding);
        if (m.showBd && m.border > 0.f) dl->AddRect(a, b, C32(m.bd), m.rounding, 0, m.border);
        dl->AddText(f, fs, ImVec2(a.x + 12, a.y + 8), C32(m.text), t);
        ImGui::Dummy(ImVec2(b.x - a.x, b.y - a.y));
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

static void DrawMenu(ImVec2 disp) {
    ApplyTheme();
    float w = fminf(900.f, disp.x - 40.f), h = fminf(640.f, disp.y - 40.f);
    ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2((disp.x - w) / 2, (disp.y - h) / 2), ImGuiCond_FirstUseEver);
    ImGui::Begin("KURO CLIENT", nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    {
        const char* hint = "Right Shift to close";
        ImVec2 wp = ImGui::GetWindowPos();
        ImVec2 ts = ImGui::CalcTextSize(hint);
        ImGui::GetWindowDrawList()->AddText(ImVec2(wp.x + w - ts.x - 16, wp.y + 5), IM_COL32(170, 160, 210, 255), hint);
    }
    if (g_page < 0 || g_page >= NMOD) MenuGrid(); else MenuModule(g_page);
    ImGui::End();
}

static void DrawHud(int i) {
    Mod& m = S.m[i];
    if (!m.en) return;
    char t[48]; HudText(i, t, sizeof(t));
    ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (!g_menu) fl |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove;
    // While the menu is open the boxes can be dragged; otherwise our saved position is applied every frame.
    ImGui::SetNextWindowPos(ImVec2(m.x, m.y), (g_menu && !g_posDirty) ? ImGuiCond_FirstUseEver : ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, m.rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, m.showBd ? m.border : 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 8));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, V4(m.bg, m.showBg ? m.alpha : 0.f));
    ImGui::PushStyleColor(ImGuiCol_Border, V4(m.bd));
    ImGui::PushStyleColor(ImGuiCol_Text, V4(m.text));
    char name[16]; snprintf(name, sizeof(name), "hud%d", i);
    ImGui::Begin(name, nullptr, fl);
    ImGui::SetWindowFontScale(m.scale);
    ImGui::TextUnformatted(t);
    if (g_menu && !g_posDirty) { ImVec2 wp = ImGui::GetWindowPos(); m.x = wp.x; m.y = wp.y; }
    ImGui::End();
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(3);
}

static HRESULT __stdcall hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    static bool failed = false;
    if (!g_init && !failed) {
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&g_dev)) && g_dev) {
            g_dev->GetImmediateContext(&g_ctx);
            ImGui::CreateContext();
            ImGui::GetIO().IniFilename = nullptr;
            ImGui_ImplDX11_Init(g_dev, g_ctx);
            MakeRtv(sc);
            g_last = Clock::now();
            LoadSettings();
            { DXGI_SWAP_CHAIN_DESC d0{}; sc->GetDesc(&d0); g_hwnd = d0.OutputWindow; }
            if (g_hwnd) g_oldWndProc = (WNDPROC)SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)KuroWndProc);
            g_init = true;
            CreateThread(nullptr, 0, PingThread, nullptr, 0, nullptr);
            LogLine("kuro: DX11 overlay ready");
        } else {
            failed = true;
            LogLine("kuro: swapchain is not DX11 (game may be using DX12). Overlay disabled.");
        }
    }
    if (g_init && g_rtv) {
        auto now = Clock::now();
        float dt = std::chrono::duration<float>(now - g_last).count();
        g_last = now;
        g_frames.push_back(now);
        Trim(g_frames, now);

        bool l = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        bool r = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
        if (l && !g_lDown) g_lmb.push_back(now);
        if (r && !g_rDown) g_rmb.push_back(now);
        g_lDown = l; g_rDown = r;
        Trim(g_lmb, now); Trim(g_rmb, now);

        DXGI_SWAP_CHAIN_DESC d{};
        sc->GetDesc(&d);
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2((float)d.BufferDesc.Width, (float)d.BufferDesc.Height);
        io.DeltaTime = dt > 0.0001f ? dt : 0.0001f;

        bool rs = (GetAsyncKeyState(VK_RSHIFT) & 0x8000) != 0;
        if (rs && !g_rshiftDown) { g_menu = !g_menu; if (!g_menu) SaveSettings(); }
        g_rshiftDown = rs;

        io.MouseDrawCursor = g_menu;
        if (g_menu && g_hwnd) {
            POINT pt; RECT rc;
            if (GetCursorPos(&pt) && ScreenToClient(g_hwnd, &pt) && GetClientRect(g_hwnd, &rc) && rc.right > 0 && rc.bottom > 0)
                io.AddMousePosEvent(pt.x * (float)d.BufferDesc.Width / rc.right, pt.y * (float)d.BufferDesc.Height / rc.bottom);
            io.AddMouseButtonEvent(0, l);
            io.AddMouseButtonEvent(1, r);
        } else {
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
            io.AddMouseButtonEvent(0, false);
            io.AddMouseButtonEvent(1, false);
        }

        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();
        for (int i = 0; i < NMOD; i++) DrawHud(i);
        g_posDirty = false;
        if (g_menu) DrawMenu(io.DisplaySize);
        ImGui::Render();

        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }
    return oPresent(sc, sync, flags);
}

static DWORD WINAPI Init(LPVOID) {
    // Dummy window + swapchain just to read the Present address from the vtable.
    WNDCLASSEXA wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "hud_dummy";
    RegisterClassExA(&wc);
    HWND hwnd = CreateWindowA("hud_dummy", "d", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) { LogLine("kuro: dummy swapchain failed"); return 0; }
    void** vt = *(void***)sc;
    void* present = vt[8];
    sc->Release(); dev->Release(); ctx->Release();
    DestroyWindow(hwnd);
    UnregisterClassA("hud_dummy", wc.hInstance);

    if (MH_Initialize() != MH_OK) { LogLine("kuro: MH_Initialize failed"); return 0; }
    if (MH_CreateHook(present, (void*)hkPresent, (void**)&oPresent) != MH_OK ||
        MH_EnableHook(present) != MH_OK) { LogLine("kuro: hook failed"); return 0; }
    LogLine("kuro: Present hooked");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        CreateThread(nullptr, 0, Init, nullptr, 0, nullptr);
    }
    return TRUE;
}
