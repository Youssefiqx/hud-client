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
#include <dxgi1_4.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <cfloat>
#include <cmath>
#include <deque>
#include <vector>
#include <string>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx11.h"

#define KURO_VERSION "5.4"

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

// Folder shared with the Kuro Launcher (so config can be exported/imported). Falls back to the temp folder.
static std::string ConfigDir() {
    static std::string d;
    if (!d.empty()) return d;
    char p[MAX_PATH];
    DWORD n = ExpandEnvironmentStringsA("%PUBLIC%\\KuroClient\\", p, MAX_PATH);
    if (n > 0 && n <= MAX_PATH) {
        CreateDirectoryA(std::string(p).substr(0, strlen(p) - 1).c_str(), nullptr);
        std::string probe = std::string(p) + "kuro_probe.tmp";
        FILE* f = fopen(probe.c_str(), "w");
        if (f) { fclose(f); DeleteFileA(probe.c_str()); d = p; return d; }
    }
    char t[MAX_PATH];
    if (GetTempPathA(MAX_PATH, t)) d = t; else d = "";
    return d;
}

static void LogLine(const char* s) {
    std::string path = ConfigDir() + "hud_log.txt";
    if (path.size() < 12) return;
    FILE* f = fopen(path.c_str(), "a");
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
static const int NMOD = 7;     // 0 FPS, 1 CPS, 2 Ping (styled HUD boxes), 3 Sprint, 4 Commands, 5 Auto GG, 6 Zoom
static const int NHUD = 3;
static const char* MOD_NAME[NMOD] = {"FPS", "CPS", "Ping", "Sprint", "Commands", "GG", "Zoom"};
static const char* MOD_DESC[NMOD] = {"Shows frames per second", "Clicks per second", "Server latency",
    "Toggle or hold sprint", "Keys that send commands", "Key that sends your gg", "Hold a key to zoom"};
static const int MAXCMD = 8;

struct Mod {
    bool en = false;
    int key = 0;                                // keybind (toggle for HUD modules, action key for others)
    bool showStatus = true;                     // Sprint: show the status box
    float scale = 1.0f, alpha = 0.75f, rounding = 8.0f, border = 2.0f;
    float text[3] = {0.922f, 0.902f, 1.0f};   // #EBE6FF
    float bg[3] = {0.133f, 0.102f, 0.243f};   // #221A3E
    float bd[3] = {0.620f, 0.549f, 1.0f};     // #9E8CFF
    bool showBg = true, showBd = true;
    float x = 10, y = 10;
};
struct CmdEntry { char text[96] = {0}; int key = 0; };
struct Settings {
    Mod m[NMOD];
    int theme = 0;                              // 0 Ice Purple, 1 Frost, 2 Violet, 3 Rose, 4 Custom
    float custom[3] = {0.62f, 0.55f, 1.0f};
    int menuKey = 0x4B;                         // K
    bool gameplayOnly = true;                   // keybinds only fire while playing (not in chat / menus)
    int chatKey = 0x54;                         // T
    int sprintMode = 0;                         // 0 toggle, 1 hold
    int sprintGameKey = 0xA2;                   // Left Ctrl = sprint in Minecraft
    int fwdKey = 0x57;                          // W
    int cmdDelay = 150;                         // ms to wait after opening chat
    CmdEntry cmds[MAXCMD];
    int ncmds = 0;
    char gg[32] = "gg";
    float zoom = 3.0f;
    Settings() {
        m[0].y = 10; m[1].y = 50; m[2].y = 90; m[3].y = 130;
        m[3].key = 0x56;   // V
        m[6].key = 0x5A;   // Z
    }
};
static Settings S;
static std::atomic<bool> g_menu{false};
static int g_page = -1;          // -1 = module grid, else module index
static bool g_posDirty = false;  // force HUD positions to be re-applied
static HWND g_hwnd = nullptr;
static WNDPROC g_oldWndProc = nullptr;
static bool g_cur[256] = {}, g_prev[256] = {};
static unsigned g_capId = 0;     // id of the keybind button waiting for a key (0 = none)
static std::atomic<bool> g_sending{false};
static bool g_sprintOn = false;
static std::atomic<bool> g_zoomHold{false};   // zoom key is held right now
static std::atomic<int> g_wheel{0};           // mouse wheel units collected while zooming
static std::atomic<bool> g_rawWheelSeen{false};
static std::atomic<bool> g_llOk{false};
static float g_zoomCur = 1.0f;                // smoothed zoom level actually drawn
static ID3D11PixelShader* g_zoomPS = nullptr;
static bool g_zoomShaderTried = false;

static const char* THEME_NAME[5] = {"Ice Purple", "Frost", "Violet", "Rose", "Custom"};
static const float THEME_RGB[4][3] = {
    {0.62f, 0.55f, 1.00f}, {0.59f, 0.82f, 1.00f}, {0.73f, 0.40f, 1.00f}, {1.00f, 0.54f, 0.77f}};
static const float* Accent() { return S.theme >= 0 && S.theme < 4 ? THEME_RGB[S.theme] : S.custom; }

static std::string SettingsPath() {
    return ConfigDir() + "kuro_settings.txt";
}
static void SaveSettings() {
    std::string p = SettingsPath(); if (p.empty()) return;
    FILE* f = fopen(p.c_str(), "w"); if (!f) return;
    fprintf(f, "fmt 2\n");
    fprintf(f, "theme %d %f %f %f\n", S.theme, S.custom[0], S.custom[1], S.custom[2]);
    fprintf(f, "gen %d %d %d %d %d %d %d %f\n", S.menuKey, S.gameplayOnly, S.chatKey, S.sprintMode, S.sprintGameKey,
        S.fwdKey, S.cmdDelay, S.zoom);
    fprintf(f, "gg %s\n", S.gg);
    for (int i = 0; i < NMOD; i++) {
        const Mod& m = S.m[i];
        fprintf(f, "mod %d %d %d %d %f %f %f %f %d %d %f %f %f %f %f %f %f %f %f %f %f\n", i, m.en, m.key, m.showStatus,
            m.scale, m.alpha, m.rounding, m.border, m.showBg, m.showBd, m.x, m.y, m.text[0], m.text[1], m.text[2],
            m.bg[0], m.bg[1], m.bg[2], m.bd[0], m.bd[1], m.bd[2]);
    }
    for (int i = 0; i < S.ncmds; i++) fprintf(f, "cmd %d %d %s\n", i, S.cmds[i].key, S.cmds[i].text);
    fclose(f);
}
static float Clamp(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
static int ClampI(int v, int a, int b) { return v < a ? a : (v > b ? b : v); }
static void LoadSettings() {
    std::string p = SettingsPath(); if (p.empty()) return;
    FILE* f = fopen(p.c_str(), "r"); if (!f) return;
    Settings t; char line[512]; bool fmtOk = false;
    while (fgets(line, sizeof(line), f)) {
        size_t L = strlen(line); while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
        if (strncmp(line, "fmt 2", 5) == 0) { fmtOk = true; continue; }
        int th; float a, b, c;
        if (sscanf(line, "theme %d %f %f %f", &th, &a, &b, &c) == 4) {
            if (th >= 0 && th <= 4) t.theme = th;
            t.custom[0] = Clamp(a, 0, 1); t.custom[1] = Clamp(b, 0, 1); t.custom[2] = Clamp(c, 0, 1);
            continue;
        }
        int g1, g2, g3, g4, g5, g6, g7; float z;
        if (sscanf(line, "gen %d %d %d %d %d %d %d %f", &g1, &g2, &g3, &g4, &g5, &g6, &g7, &z) == 8) {
            t.menuKey = ClampI(g1, 0, 255); t.gameplayOnly = g2 != 0; t.chatKey = ClampI(g3, 0, 255);
            t.sprintMode = g4 ? 1 : 0; t.sprintGameKey = ClampI(g5, 0, 255); t.fwdKey = ClampI(g6, 0, 255);
            t.cmdDelay = ClampI(g7, 50, 1000); t.zoom = Clamp(z, 1.5f, 8.f);
            continue;
        }
        char word[32];
        if (sscanf(line, "gg %31[^\n]", word) == 1) { strncpy(t.gg, word, 31); t.gg[31] = 0; continue; }
        int ci, ck; char txt[96];
        if (sscanf(line, "cmd %d %d %95[^\n]", &ci, &ck, txt) == 3 && ci >= 0 && ci < MAXCMD) {
            strncpy(t.cmds[ci].text, txt, 95); t.cmds[ci].text[95] = 0; t.cmds[ci].key = ClampI(ck, 0, 255);
            if (ci + 1 > t.ncmds) t.ncmds = ci + 1;
            continue;
        }
        int i, en, ss, sb, sd; Mod m;
        if (sscanf(line, "mod %d %d %d %d %f %f %f %f %d %d %f %f %f %f %f %f %f %f %f %f %f", &i, &en, &m.key, &ss, &m.scale,
                &m.alpha, &m.rounding, &m.border, &sb, &sd, &m.x, &m.y, &m.text[0], &m.text[1], &m.text[2], &m.bg[0],
                &m.bg[1], &m.bg[2], &m.bd[0], &m.bd[1], &m.bd[2]) == 21 && i >= 0 && i < NMOD) {
            m.en = en != 0; m.showStatus = ss != 0; m.showBg = sb != 0; m.showBd = sd != 0;
            m.key = ClampI(m.key, 0, 255);
            m.scale = Clamp(m.scale, 0.5f, 3.f); m.alpha = Clamp(m.alpha, 0, 1);
            m.rounding = Clamp(m.rounding, 0, 20); m.border = Clamp(m.border, 0, 6);
            m.x = Clamp(m.x, 0, 8000); m.y = Clamp(m.y, 0, 8000);
            for (int k = 0; k < 3; k++) { m.text[k] = Clamp(m.text[k], 0, 1); m.bg[k] = Clamp(m.bg[k], 0, 1); m.bd[k] = Clamp(m.bd[k], 0, 1); }
            t.m[i] = m;
        }
    }
    fclose(f);
    if (!fmtOk) { LogLine("kuro: old-format settings file ignored, using defaults (all modules off)"); return; }
    S = t;
    int on = 0; for (int i = 0; i < NMOD; i++) if (S.m[i].en) on++;
    char msg[96]; snprintf(msg, sizeof(msg), "kuro: settings loaded from file, %d module(s) enabled", on);
    LogLine(msg);
}

// ---- cursor hooks: while the menu is open the game must not re-center or clip the mouse ----
using SetCursorPosFn = BOOL(WINAPI*)(int, int);
using ClipCursorFn = BOOL(WINAPI*)(const RECT*);
static SetCursorPosFn oSetCursorPos = nullptr;
static ClipCursorFn oClipCursor = nullptr;
static std::atomic<int> g_cSetCur{0}, g_cClip{0}, g_cGetCur{0}, g_cRawData{0}, g_cRawBuf{0};
static BOOL WINAPI hkSetCursorPos(int x, int y) { if (g_menu) { g_cSetCur++; return TRUE; } return oSetCursorPos(x, y); }
static BOOL WINAPI hkClipCursor(const RECT* r) { if (g_menu) { g_cClip++; } if (g_menu) return oClipCursor ? oClipCursor(nullptr) : TRUE; return oClipCursor(r); }

// While the menu is open the game must see a frozen mouse: same cursor position, no raw movement, no buttons.
using GetCursorPosFn = BOOL(WINAPI*)(LPPOINT);
using GetRawInputDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using GetRawInputBufferFn = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
static GetCursorPosFn oGetCursorPos = nullptr;
static GetRawInputDataFn oGetRawInputData = nullptr;
static GetRawInputBufferFn oGetRawInputBuffer = nullptr;
static POINT g_lockPt = {0, 0};
static BOOL RealCursorPos(POINT* p) { return oGetCursorPos ? oGetCursorPos(p) : GetCursorPos(p); }
static BOOL WINAPI hkGetCursorPos(LPPOINT p) {
    if (g_menu && p) { g_cGetCur++; *p = g_lockPt; return TRUE; }
    return oGetCursorPos(p);
}
using GetCursorInfoFn = BOOL(WINAPI*)(PCURSORINFO);
static GetCursorInfoFn oGetCursorInfo = nullptr;
static BOOL WINAPI hkGetCursorInfo(PCURSORINFO ci) {
    BOOL r = oGetCursorInfo(ci);
    if (g_menu && r && ci) ci->ptScreenPos = g_lockPt;
    return r;
}
static GetCursorPosFn oGetPhysCursorPos = nullptr;
static BOOL WINAPI hkGetPhysCursorPos(LPPOINT p) {
    if (g_menu && p) { *p = g_lockPt; return TRUE; }
    return oGetPhysCursorPos(p);
}
// Take the game's raw mouse registration away while the menu is open (and give it back after).
static std::vector<RAWINPUTDEVICE> g_savedRid;
static void FreezeRawMouse() {
    g_savedRid.clear();
    UINT n = 0;
    GetRegisteredRawInputDevices(nullptr, &n, sizeof(RAWINPUTDEVICE));
    char m[96];
    if (n) {
        std::vector<RAWINPUTDEVICE> v(n);
        if (GetRegisteredRawInputDevices(v.data(), &n, sizeof(RAWINPUTDEVICE)) != (UINT)-1)
            for (UINT i = 0; i < n; i++) if (v[i].usUsagePage == 1 && v[i].usUsage == 2) g_savedRid.push_back(v[i]);
    }
    snprintf(m, sizeof(m), "kuro: raw mouse registrations found: %d", (int)g_savedRid.size());
    LogLine(m);
    std::vector<RAWINPUTDEVICE> rm;
    for (auto d : g_savedRid) { d.dwFlags = RIDEV_REMOVE; d.hwndTarget = nullptr; rm.push_back(d); }
    if (!rm.empty()) RegisterRawInputDevices(rm.data(), (UINT)rm.size(), sizeof(RAWINPUTDEVICE));
}
static void RestoreRawMouse() {
    if (!g_savedRid.empty()) RegisterRawInputDevices(g_savedRid.data(), (UINT)g_savedRid.size(), sizeof(RAWINPUTDEVICE));
    g_savedRid.clear();
}
static void ZeroMouse(RAWINPUT* ri) {
    if (!ri || ri->header.dwType != RIM_TYPEMOUSE) return;
    if (g_menu) {
        ri->data.mouse.lLastX = 0; ri->data.mouse.lLastY = 0;
        ri->data.mouse.usButtonFlags = 0; ri->data.mouse.usButtonData = 0; ri->data.mouse.ulRawButtons = 0;
    } else if (g_zoomHold && (ri->data.mouse.usButtonFlags & RI_MOUSE_WHEEL)) {
        // wheel belongs to zoom while the zoom key is held, not to the hotbar
        if (!g_llOk) { g_wheel += (short)ri->data.mouse.usButtonData; g_rawWheelSeen = true; }
        ri->data.mouse.usButtonFlags &= ~RI_MOUSE_WHEEL; ri->data.mouse.usButtonData = 0;
    }
}
static UINT WINAPI hkGetRawInputData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT hdr) {
    UINT r = oGetRawInputData(h, cmd, data, size, hdr);
    if (g_menu) g_cRawData++;
    if ((g_menu || g_zoomHold) && data && cmd == RID_INPUT && r != (UINT)-1) ZeroMouse((RAWINPUT*)data);
    return r;
}
static UINT WINAPI hkGetRawInputBuffer(PRAWINPUT data, PUINT size, UINT hdr) {
    UINT n = oGetRawInputBuffer(data, size, hdr);
    if (g_menu) g_cRawBuf++;
    if ((g_menu || g_zoomHold) && data && n != (UINT)-1) {
        RAWINPUT* ri = data;
        for (UINT i = 0; i < n; i++) {
            ZeroMouse(ri);
            ri = (RAWINPUT*)(((ULONG_PTR)ri + ri->header.dwSize + 7) & ~(ULONG_PTR)7);
        }
    }
    return n;
}

// While the menu is open the game gets no mouse or key-press messages (so the camera does not spin and you do not attack).
static LRESULT CALLBACK KuroWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (!g_menu && g_zoomHold && m == WM_MOUSEWHEEL) {
        if (!g_llOk && !g_rawWheelSeen) g_wheel += GET_WHEEL_DELTA_WPARAM(w);
        return 0;
    }
    if (g_menu && g_init) {
        switch (m) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        case WM_MOUSEWHEEL:
        case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_CHAR:
            return 0;
        case WM_INPUT:
            return DefWindowProcW(h, m, w, l);
        }
    }
    return CallWindowProcW(g_oldWndProc, h, m, w, l);
}

// ---- keyboard / input injection ----
static bool IsExtended(int vk) {
    switch (vk) { case 0xA3: case 0xA5: case 0x2D: case 0x2E: case 0x24: case 0x23: case 0x21: case 0x22:
    case 0x25: case 0x26: case 0x27: case 0x28: case 0x90: case 0x6F: return true; }
    return false;
}
static void SendKey(int vk, bool down) {
    if (vk <= 0 || vk > 254) return;
    INPUT in{}; in.type = INPUT_KEYBOARD;
    in.ki.wVk = (WORD)vk;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP) | (IsExtended(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &in, sizeof(in));
}
static void TapKey(int vk) { SendKey(vk, true); Sleep(15); SendKey(vk, false); Sleep(15); }
static void TypeChar(wchar_t c) {
    SHORT r = VkKeyScanW(c);
    if (r == -1 || (r & 0x600)) {   // not on this layout, or needs Ctrl/Alt: send as unicode
        INPUT in[2]{};
        in[0].type = INPUT_KEYBOARD; in[0].ki.wScan = c; in[0].ki.dwFlags = KEYEVENTF_UNICODE;
        in[1] = in[0]; in[1].ki.dwFlags |= KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT)); Sleep(15);
        return;
    }
    bool shift = (r & 0x100) != 0;
    if (shift) SendKey(VK_LSHIFT, true);
    TapKey(r & 0xFF);
    if (shift) SendKey(VK_LSHIFT, false);
}
struct SendJob { char text[128]; int chatKey; int delay; };
static DWORD WINAPI SendThread(LPVOID p) {
    SendJob* j = (SendJob*)p;
    TapKey(j->chatKey);
    Sleep(j->delay);
    wchar_t w[128];
    int n = MultiByteToWideChar(CP_UTF8, 0, j->text, -1, w, 128);
    for (int i = 0; i + 1 < n; i++) TypeChar(w[i]);
    Sleep(40);
    TapKey(VK_RETURN);
    delete j;
    g_sending = false;
    return 0;
}
static void QueueSend(const char* text) {
    if (!text || !text[0] || g_sending) return;
    g_sending = true;
    SendJob* j = new SendJob{};
    strncpy(j->text, text, 127);
    j->chatKey = S.chatKey ? S.chatKey : 0x54;
    j->delay = S.cmdDelay;
    HANDLE h = CreateThread(nullptr, 0, SendThread, j, 0, nullptr);
    if (h) CloseHandle(h); else { delete j; g_sending = false; }
}

static bool Pressed(int vk) { return vk > 0 && vk < 256 && g_cur[vk] && !g_prev[vk]; }
static bool Down(int vk) { return vk > 0 && vk < 256 && g_cur[vk]; }

static bool CursorHidden() {
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci)) return false;
    return !(ci.flags & CURSOR_SHOWING) || ci.hCursor == nullptr;
}

// Typing into the menu: read keys by polling (no dependence on game messages).
static void FeedKeys(ImGuiIO& io) {
    static Clock::time_point nextRep[256];
    HKL hkl = GetKeyboardLayout(GetWindowThreadProcessId(g_hwnd, nullptr));
    bool shift = g_cur[VK_LSHIFT] || g_cur[VK_RSHIFT];
    bool caps = (GetKeyState(VK_CAPITAL) & 1) != 0;
    auto now = Clock::now();
    for (int vk = 8; vk < 255; vk++) {
        if ((vk >= 0x10 && vk <= 0x12) || (vk >= 0xA0 && vk <= 0xA5)) continue;
        if (!g_cur[vk]) continue;
        bool fire = false;
        if (!g_prev[vk]) { fire = true; nextRep[vk] = now + std::chrono::milliseconds(450); }
        else if (now >= nextRep[vk]) { fire = true; nextRep[vk] = now + std::chrono::milliseconds(35); }
        if (!fire) continue;
        ImGuiKey k = ImGuiKey_None;
        switch (vk) {
        case VK_BACK: k = ImGuiKey_Backspace; break;
        case VK_DELETE: k = ImGuiKey_Delete; break;
        case VK_LEFT: k = ImGuiKey_LeftArrow; break;
        case VK_RIGHT: k = ImGuiKey_RightArrow; break;
        case VK_HOME: k = ImGuiKey_Home; break;
        case VK_END: k = ImGuiKey_End; break;
        case VK_RETURN: k = ImGuiKey_Enter; break;
        }
        if (k != ImGuiKey_None) { io.AddKeyEvent(k, true); io.AddKeyEvent(k, false); continue; }
        if (!io.WantTextInput) continue;
        BYTE ks[256] = {0};
        if (shift) ks[VK_SHIFT] = 0x80;
        if (caps) ks[VK_CAPITAL] = 1;
        WCHAR buf[4] = {0};
        UINT sc = MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC, hkl);
        int n = ToUnicodeEx(vk, sc, ks, buf, 4, 4, hkl);
        if (n == 1 && buf[0] >= 32) io.AddInputCharacter(buf[0]);
    }
}

// ---- zoom: crop the centre of the finished game frame and scale it up (digital zoom) ----
static ID3D11Texture2D* g_zoomTex = nullptr;
static ID3D11ShaderResourceView* g_zoomSrv = nullptr;
static ID3D11BlendState* g_opaque = nullptr;
static UINT g_zw = 0, g_zh = 0; static DXGI_FORMAT g_zfmt = DXGI_FORMAT_UNKNOWN;
static bool g_zoomFailed = false;
static void ZoomOpaqueCB(const ImDrawList*, const ImDrawCmd*) {
    float bf[4] = {0, 0, 0, 0};
    g_ctx->OMSetBlendState(g_opaque, bf, 0xffffffff);
    if (g_zoomPS) g_ctx->PSSetShader(g_zoomPS, nullptr, 0);
}
// Smooth (Catmull-Rom) resampling shader, compiled at runtime. If this fails we fall back to plain bilinear.
static const char* ZOOM_PS =
"Texture2D tex : register(t0);\n"
"SamplerState smp : register(s0);\n"
"struct PSI { float4 pos : SV_POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };\n"
"float4 main(PSI i) : SV_Target {\n"
"  uint w, h; tex.GetDimensions(w, h); float2 ts = float2(w, h);\n"
"  float2 sp = i.uv * ts; float2 t1 = floor(sp - 0.5) + 0.5; float2 f = sp - t1;\n"
"  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
"  float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
"  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
"  float2 w3 = f * f * (-0.5 + 0.5 * f);\n"
"  float2 w12 = w1 + w2; float2 o12 = w2 / w12;\n"
"  float2 t0 = (t1 - 1.0) / ts; float2 t3 = (t1 + 2.0) / ts; float2 t12 = (t1 + o12) / ts;\n"
"  float4 r = 0;\n"
"  r += tex.SampleLevel(smp, float2(t0.x, t0.y), 0) * w0.x * w0.y;\n"
"  r += tex.SampleLevel(smp, float2(t12.x, t0.y), 0) * w12.x * w0.y;\n"
"  r += tex.SampleLevel(smp, float2(t3.x, t0.y), 0) * w3.x * w0.y;\n"
"  r += tex.SampleLevel(smp, float2(t0.x, t12.y), 0) * w0.x * w12.y;\n"
"  r += tex.SampleLevel(smp, float2(t12.x, t12.y), 0) * w12.x * w12.y;\n"
"  r += tex.SampleLevel(smp, float2(t3.x, t12.y), 0) * w3.x * w12.y;\n"
"  r += tex.SampleLevel(smp, float2(t0.x, t3.y), 0) * w0.x * w3.y;\n"
"  r += tex.SampleLevel(smp, float2(t12.x, t3.y), 0) * w12.x * w3.y;\n"
"  r += tex.SampleLevel(smp, float2(t3.x, t3.y), 0) * w3.x * w3.y;\n"
"  return float4(saturate(r.rgb), 1.0);\n"
"}\n";
static void InitZoomShader() {
    if (g_zoomShaderTried) return;
    g_zoomShaderTried = true;
    typedef HRESULT(WINAPI * PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
    if (!dll) { LogLine("kuro: d3dcompiler not found, zoom uses basic smoothing"); return; }
    PFN_Compile comp = (PFN_Compile)GetProcAddress(dll, "D3DCompile");
    if (!comp) return;
    ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
    HRESULT hr = comp(ZOOM_PS, strlen(ZOOM_PS), "zoom", nullptr, nullptr, "main", "ps_5_0", 0, 0, &blob, &err);
    if (FAILED(hr) || !blob) { LogLine("kuro: zoom shader compile failed, using basic smoothing"); if (err) err->Release(); return; }
    if (FAILED(g_dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_zoomPS))) { g_zoomPS = nullptr; LogLine("kuro: zoom shader create failed"); }
    blob->Release();
    if (err) err->Release();
}
static bool UpdateZoomCopy(IDXGISwapChain* sc) {
    if (g_zoomFailed) return false;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return false;
    D3D11_TEXTURE2D_DESC d; bb->GetDesc(&d);
    bool ok = false;
    if (d.SampleDesc.Count == 1) {
        if (!g_zoomTex || d.Width != g_zw || d.Height != g_zh || d.Format != g_zfmt) {
            if (g_zoomSrv) { g_zoomSrv->Release(); g_zoomSrv = nullptr; }
            if (g_zoomTex) { g_zoomTex->Release(); g_zoomTex = nullptr; }
            D3D11_TEXTURE2D_DESC nd = d;
            nd.BindFlags = D3D11_BIND_SHADER_RESOURCE; nd.Usage = D3D11_USAGE_DEFAULT; nd.CPUAccessFlags = 0; nd.MiscFlags = 0;
            nd.MipLevels = 1; nd.ArraySize = 1;
            if (SUCCEEDED(g_dev->CreateTexture2D(&nd, nullptr, &g_zoomTex))) {
                if (FAILED(g_dev->CreateShaderResourceView(g_zoomTex, nullptr, &g_zoomSrv))) {
                    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
                    sv.Format = (d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
                    g_dev->CreateShaderResourceView(g_zoomTex, &sv, &g_zoomSrv);
                }
            }
            g_zw = d.Width; g_zh = d.Height; g_zfmt = d.Format;
            if (!g_zoomSrv) { g_zoomFailed = true; LogLine("kuro: zoom texture setup failed on this swapchain format"); }
        }
        if (!g_opaque) {
            D3D11_BLEND_DESC bd{};
            bd.RenderTarget[0].BlendEnable = FALSE;
            bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            g_dev->CreateBlendState(&bd, &g_opaque);
        }
        InitZoomShader();
        if (g_zoomSrv && g_opaque) { g_ctx->CopyResource(g_zoomTex, bb); ok = true; }
    }
    bb->Release();
    return ok;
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

static const char* KeyName(int vk) {
    static char bufs[8][40]; static int idx = 0;
    char* b = bufs[idx++ & 7];
    if (vk <= 0) return "None";
    if (vk == 4) return "Mouse 3";
    if (vk == 5) return "Mouse 4";
    if (vk == 6) return "Mouse 5";
    UINT sc = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    LONG lp = (LONG)(sc << 16) | (IsExtended(vk) ? (1 << 24) : 0);
    if (GetKeyNameTextA(lp, b, 40) <= 0) snprintf(b, 40, "Key %d", vk);
    return b;
}

// Button that shows a key and waits for the next key press when clicked. Esc clears the key.
static void KeyButton(const char* id, int* vk, float w = 120.f) {
    ImGui::PushID(id);
    unsigned gid = ImGui::GetID("kb");
    bool cap = (g_capId == gid);
    char label[64];
    snprintf(label, sizeof(label), "%s###kbtn", cap ? "Press a key..." : KeyName(*vk));
    if (ImGui::Button(label, ImVec2(w, 26))) { g_capId = cap ? 0 : gid; cap = (g_capId == gid); }
    if (cap) {
        for (int k = 3; k < 255; k++) {
            if (k == VK_SHIFT || k == VK_CONTROL || k == VK_MENU) continue;
            if (g_cur[k] && !g_prev[k]) {
                if (k == VK_ESCAPE) *vk = 0; else *vk = k;
                g_capId = 0;
                break;
            }
        }
    }
    ImGui::PopID();
}

static void HudText(int i, char* buf, size_t n) {
    if (i == 0) snprintf(buf, n, "FPS: %d", (int)g_frames.size());
    else if (i == 1) snprintf(buf, n, "CPS: %d | %d", (int)g_lmb.size(), (int)g_rmb.size());
    else if (i == 2) { int p = g_ping.load(); if (p >= 0) snprintf(buf, n, "Ping: %d ms", p); else snprintf(buf, n, "Ping: --"); }
    else snprintf(buf, n, g_sprintOn ? (S.sprintMode ? "Sprint: Holding" : "Sprint: Toggled") : "Sprint: Off");
}

static void PreviewStr(int i, char* b, size_t n) {
    if (i == 0) snprintf(b, n, "%d", (int)g_frames.size());
    else if (i == 1) snprintf(b, n, "%d | %d", (int)g_lmb.size(), (int)g_rmb.size());
    else if (i == 2) { int p = g_ping.load(); if (p >= 0) snprintf(b, n, "%d ms", p); else snprintf(b, n, "--"); }
    else if (i == 3) snprintf(b, n, "%s", S.sprintMode ? "Hold" : "Toggle");
    else if (i == 4) snprintf(b, n, "%d commands", S.ncmds);
    else if (i == 5) snprintf(b, n, "%s", S.gg);
    else snprintf(b, n, "%.1fx", S.zoom);
}

static bool Card(const char* id, int i, ImVec2 size) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool soon = (i < 0);
    ImGui::SetNextItemAllowOverlap();
    bool clicked = ImGui::InvisibleButton(id, size) && !soon;
    bool hov = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float* A = Accent();
    ImU32 card = ImGui::ColorConvertFloat4ToU32(Mix(MENU_BG, A, hov && !soon ? 0.22f : 0.14f));
    bool en = soon ? false : S.m[i].en;
    ImU32 border = C32(A, soon ? 0.25f : (en ? 1.0f : 0.45f));
    dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), card, 10);
    dl->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), border, 10, 0, 2);
    ImFont* f = ImGui::GetFont();
    float fs = ImGui::GetFontSize();
    ImU32 titleCol = soon ? C32(A, 0.5f) : C32(TITLE_BLUE);
    ImU32 grey = ImGui::ColorConvertFloat4ToU32(ImVec4(0.62f, 0.60f, 0.78f, soon ? 0.6f : 1.f));
    dl->AddText(f, fs * 1.4f, ImVec2(p.x + 14, p.y + 10), titleCol, soon ? "More soon" : MOD_NAME[i]);
    dl->AddText(ImVec2(p.x + 14, p.y + 10 + fs * 1.4f + 3), grey, soon ? "Coming later" : MOD_DESC[i]);
    ImVec2 b0(p.x + 14, p.y + 68), b1(p.x + size.x - 14, p.y + 68 + 34);
    dl->AddRectFilled(b0, b1, ImGui::ColorConvertFloat4ToU32(Mix(MENU_BG, A, soon ? 0.08f : 0.28f)), 8);
    if (!soon) {
        char t[48], pv[64]; PreviewStr(i, t, sizeof(t));
        snprintf(pv, sizeof(pv), "Preview: %s", t);
        ImVec2 ts = ImGui::CalcTextSize(pv);
        dl->AddText(ImVec2((b0.x + b1.x - ts.x) / 2, (b0.y + b1.y - ts.y) / 2), IM_COL32(235, 230, 255, 255), pv);
        dl->AddText(ImVec2(p.x + 14, p.y + size.y - 28), IM_COL32(235, 230, 255, 255), "Enabled");
        char tid[32]; snprintf(tid, sizeof(tid), "%s_t", id);
        Toggle(tid, &S.m[i].en, ImVec2(p.x + size.x - 14 - 44, p.y + size.y - 32));
    } else {
        ImVec2 ts = ImGui::CalcTextSize("+");
        dl->AddText(f, fs * 1.8f, ImVec2(p.x + (size.x - ts.x) / 2 - 2, p.y + size.y - 38), C32(A, 0.5f), "+");
    }
    return clicked;
}

static void ResetPositions() {
    Settings d;
    for (int i = 0; i < NMOD; i++) { S.m[i].x = d.m[i].x; S.m[i].y = d.m[i].y; }
    g_posDirty = true;
}

static void ToggleRow(const char* label, const char* id, bool* v, float col = 190.f) {
    ImGui::AlignTextToFramePadding(); ImGui::Text("%s", label); ImGui::SameLine(col);
    ImVec2 pp = ImGui::GetCursorScreenPos();
    Toggle(id, v, ImVec2(pp.x, pp.y + 2));
    ImGui::Dummy(ImVec2(44, 26));
}

static void MenuGrid() {
    ImGui::SetWindowFontScale(1.2f);
    ImGui::TextColored(V4(TITLE_BLUE), "Modules");
    ImGui::SetWindowFontScale(1.0f);
    float avail = ImGui::GetContentRegionAvail().x, gap = 12.f;
    float cw = (avail - 3 * gap) / 4.f, ch = 140.f;
    ImVec2 o = ImGui::GetCursorScreenPos();
    for (int i = 0; i < 8; i++) {
        int row = i / 4, col = i % 4;
        ImGui::SetCursorScreenPos(ImVec2(o.x + col * (cw + gap), o.y + row * (ch + gap)));
        ImGui::PushID(i);
        char id[16]; snprintf(id, sizeof(id), "card%d", i);
        if (Card(id, i < NMOD ? i : -1, ImVec2(cw, ch))) { g_page = i; g_capId = 0; }
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(o);
    ImGui::Dummy(ImVec2(avail, 2 * ch + gap));
    ImGui::TextDisabled("Click a card to open its settings. Drag the HUD boxes on screen to move them.");

    // Theme + general panels
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 12));
    ImGui::BeginChild("theme", ImVec2(0, S.theme == 4 ? 130.f : 98.f), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::TextColored(V4(TITLE_BLUE), "Theme");
    float aw = ImGui::GetContentRegionAvail().x, tg = 10.f;
    float bw = (aw - 4 * tg) / 5.f;
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int j = 0; j < 5; j++) {
        ImVec2 a(p0.x + j * (bw + tg), p0.y), b(a.x + bw, a.y + 32);
        ImGui::SetCursorScreenPos(a);
        char id[16]; snprintf(id, sizeof(id), "th%d", j);
        if (ImGui::InvisibleButton(id, ImVec2(bw, 32))) S.theme = j;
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
    ImGui::Dummy(ImVec2(aw, 32));
    if (S.theme == 4) {
        ImGui::SetNextItemWidth(220);
        ImGui::ColorEdit3("Custom accent", S.custom, ImGuiColorEditFlags_NoInputs);
    }
    ImGui::EndChild();

    ImGui::BeginChild("general", ImVec2(0, 128.f), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::TextColored(V4(TITLE_BLUE), "General");
    ImGui::AlignTextToFramePadding(); ImGui::Text("Open menu key"); ImGui::SameLine(190); KeyButton("menukey", &S.menuKey);
    ImGui::SameLine(); ImGui::TextDisabled("(Esc clears)");
    ImGui::AlignTextToFramePadding(); ImGui::Text("Minecraft chat key"); ImGui::SameLine(190); KeyButton("chatkey", &S.chatKey);
    ToggleRow("Keybinds only while playing", "gp", &S.gameplayOnly);
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::Spacing();
    if (ImGui::Button("Reset All", ImVec2(150, 40))) { Settings d; S = d; g_posDirty = true; g_capId = 0; }
    ImGui::SameLine();
    if (ImGui::Button("Reset Pos", ImVec2(150, 40))) ResetPositions();
}

// Back button, title and Enabled toggle. Returns false when Back was pressed.
static bool Header(int i) {
    Mod& m = S.m[i];
    if (ImGui::Button("< Back", ImVec2(100, 32))) { g_page = -1; g_capId = 0; return false; }
    ImGui::SameLine();
    ImGui::SetWindowFontScale(1.3f);
    ImGui::TextColored(V4(TITLE_BLUE), "%s settings", MOD_NAME[i]);
    ImGui::SetWindowFontScale(1.0f);
    float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    ImVec2 rowPos = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddText(ImVec2(right - 44 - 70, rowPos.y + 4), IM_COL32(235, 230, 255, 255), "Enabled");
    Toggle("en", &m.en, ImVec2(right - 44, rowPos.y + 2));
    ImGui::Spacing();
    return true;
}

static void MenuModule(int i) {
    static int sel = 0;  // 0 text, 1 background, 2 border
    Mod& m = S.m[i];
    if (!Header(i)) return;

    float avail = ImGui::GetContentRegionAvail().x;
    float lw = avail * 0.57f, ph = ImGui::GetContentRegionAvail().y - 4.f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 12));
    ImGui::BeginChild("left", ImVec2(lw, ph), ImGuiChildFlags_AlwaysUseWindowPadding);
    auto label = [](const char* t) { ImGui::AlignTextToFramePadding(); ImGui::Text("%s", t); ImGui::SameLine(130); ImGui::SetNextItemWidth(-1); };
    ImGui::AlignTextToFramePadding(); ImGui::Text("Toggle key"); ImGui::SameLine(130); KeyButton("modkey", &m.key);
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
    ToggleRow("Show background", "sb", &m.showBg);
    ToggleRow("Show border", "sd", &m.showBd);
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

static void BeginPanel() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 12));
    ImGui::BeginChild("panel", ImVec2(0, ImGui::GetContentRegionAvail().y - 4.f), ImGuiChildFlags_AlwaysUseWindowPadding);
}
static void EndPanel() { ImGui::EndChild(); ImGui::PopStyleVar(); }

static void MenuSprint() {
    Mod& m = S.m[3];
    if (!Header(3)) return;
    BeginPanel();
    ImGui::AlignTextToFramePadding(); ImGui::Text("Mode"); ImGui::SameLine(210);
    ImGui::RadioButton("Toggle (press once on, again off)", &S.sprintMode, 0);
    ImGui::SameLine(); ImGui::RadioButton("Hold (sprint while held)", &S.sprintMode, 1);
    ImGui::AlignTextToFramePadding(); ImGui::Text("Kuro sprint key"); ImGui::SameLine(210); KeyButton("sprintkey", &m.key);
    ImGui::AlignTextToFramePadding(); ImGui::Text("Minecraft sprint key"); ImGui::SameLine(210); KeyButton("gamesprint", &S.sprintGameKey);
    ImGui::AlignTextToFramePadding(); ImGui::Text("Minecraft forward key"); ImGui::SameLine(210); KeyButton("fwd", &S.fwdKey);
    ToggleRow("Show status box", "ss", &m.showStatus, 210.f);
    ImGui::Spacing();
    ImGui::TextDisabled("While sprint is on and you hold forward, Kuro holds your Minecraft sprint key for you.");
    ImGui::TextDisabled("Minecraft sprint key must match Minecraft's own setting (default: Left Ctrl).");
    EndPanel();
}

static void MenuCommands() {
    if (!Header(4)) return;
    BeginPanel();
    ImGui::TextDisabled("Press a key in the game and Kuro opens chat, types the command and sends it.");
    ImGui::Spacing();
    int del = -1;
    for (int i = 0; i < S.ncmds; i++) {
        ImGui::PushID(i);
        ImGui::SetNextItemWidth(300);
        ImGui::InputText("##txt", S.cmds[i].text, sizeof(S.cmds[i].text));
        ImGui::SameLine(); KeyButton("ck", &S.cmds[i].key, 110);
        ImGui::SameLine(); if (ImGui::Button("X", ImVec2(28, 26))) del = i;
        ImGui::PopID();
    }
    if (del >= 0) {
        for (int i = del; i + 1 < S.ncmds; i++) S.cmds[i] = S.cmds[i + 1];
        S.cmds[S.ncmds - 1] = CmdEntry(); S.ncmds--;
    }
    if (S.ncmds < MAXCMD) {
        if (ImGui::Button("+ Add command", ImVec2(150, 30))) { S.cmds[S.ncmds] = CmdEntry(); strcpy(S.cmds[S.ncmds].text, "/"); S.ncmds++; }
    }
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding(); ImGui::Text("Wait after opening chat"); ImGui::SameLine(210);
    ImGui::SetNextItemWidth(200); ImGui::SliderInt("##dl", &S.cmdDelay, 50, 600, "%d ms");
    ImGui::TextDisabled("Keys only work while playing. Chat key is set in General (default T).");
    EndPanel();
}

static void MenuGG() {
    if (!Header(5)) return;
    BeginPanel();
    ImGui::AlignTextToFramePadding(); ImGui::Text("Word"); ImGui::SameLine(150);
    ImGui::SetNextItemWidth(220); ImGui::InputText("##gg", S.gg, sizeof(S.gg));
    ImGui::AlignTextToFramePadding(); ImGui::Text("Key"); ImGui::SameLine(150); KeyButton("ggkey", &S.m[5].key);
    ImGui::Spacing();
    ImGui::TextDisabled("Press the key and Kuro sends the word in chat.");
    ImGui::TextDisabled("Automatic send at match end is not available yet (Kuro cannot read the game chat).");
    EndPanel();
}

static void MenuZoom() {
    if (!Header(6)) return;
    BeginPanel();
    ImGui::AlignTextToFramePadding(); ImGui::Text("Hold key"); ImGui::SameLine(150); KeyButton("zoomkey", &S.m[6].key);
    ImGui::AlignTextToFramePadding(); ImGui::Text("Zoom amount"); ImGui::SameLine(150);
    ImGui::SetNextItemWidth(260); ImGui::SliderFloat("##zm", &S.zoom, 1.2f, 10.0f, "%.1fx");
    ImGui::Spacing();
    ImGui::TextDisabled("Hold the key to zoom in. Scroll the mouse wheel while holding it to zoom more or less.");
    ImGui::TextDisabled("This is a smooth digital zoom of the live picture. It does not change the game's FOV, so it gets softer at high zoom.");
    EndPanel();
}

static void DrawMenu(ImVec2 disp) {
    ApplyTheme();
    float w = fminf(900.f, disp.x - 40.f), h = fminf(720.f, disp.y - 40.f);
    ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2((disp.x - w) / 2, (disp.y - h) / 2), ImGuiCond_FirstUseEver);
    ImGui::Begin("KURO CLIENT v" KURO_VERSION "###kuro_main", nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    {
        char hint[64]; snprintf(hint, sizeof(hint), "%s to close", KeyName(S.menuKey));
        ImVec2 wp = ImGui::GetWindowPos();
        ImVec2 ts = ImGui::CalcTextSize(hint);
        ImGui::GetWindowDrawList()->AddText(ImVec2(wp.x + w - ts.x - 16, wp.y + 5), IM_COL32(170, 160, 210, 255), hint);
    }
    if (g_page < 0 || g_page >= NMOD) MenuGrid();
    else if (g_page < NHUD) MenuModule(g_page);
    else if (g_page == 3) MenuSprint();
    else if (g_page == 4) MenuCommands();
    else if (g_page == 5) MenuGG();
    else MenuZoom();
    ImGui::End();
}

static void DrawHud(int i) {
    Mod& m = S.m[i];
    if (!m.en) return;
    if (i == 3 && !m.showStatus) return;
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

static void OpenMenu() {
    RealCursorPos(&g_lockPt);
    g_cSetCur = g_cClip = g_cGetCur = g_cRawData = g_cRawBuf = 0;
    g_menu = true;
    FreezeRawMouse();
    if (oClipCursor) oClipCursor(nullptr); else ClipCursor(nullptr);
}
static void CloseMenu() {
    g_menu = false; g_capId = 0;
    RestoreRawMouse();
    { char m[160]; snprintf(m, sizeof(m), "kuro: game calls while menu was open: SetCursorPos=%d ClipCursor=%d GetCursorPos=%d GetRawInputData=%d GetRawInputBuffer=%d",
        g_cSetCur.load(), g_cClip.load(), g_cGetCur.load(), g_cRawData.load(), g_cRawBuf.load()); LogLine(m); }
    if (oSetCursorPos) oSetCursorPos(g_lockPt.x, g_lockPt.y);   // put the mouse back where the game had it
    SaveSettings();
}

// Keybinds: menu key, module toggle keys, sprint, commands, gg.
static void HandleKeys(ImGuiIO& io, bool focus, bool hidden) {
    bool ctrl = g_cur[VK_LCONTROL] || g_cur[VK_RCONTROL];
    bool busy = g_sending.load() || g_capId != 0 || io.WantTextInput;
    if (!busy && focus && Pressed(S.menuKey)) {
        if (g_menu) CloseMenu();
        else if (hidden || !S.gameplayOnly || ctrl) OpenMenu();
    }
    if (g_menu && focus && g_capId == 0 && Pressed(VK_ESCAPE)) CloseMenu();
    bool gameplay = focus && !g_menu && (!S.gameplayOnly || hidden) && !g_sending.load() && g_capId == 0;

    if (gameplay) {
        for (int i = 0; i < NHUD; i++) if (Pressed(S.m[i].key)) S.m[i].en = !S.m[i].en;
        if (S.m[5].en && Pressed(S.m[5].key)) QueueSend(S.gg);
        if (S.m[4].en) for (int i = 0; i < S.ncmds; i++) if (Pressed(S.cmds[i].key)) { QueueSend(S.cmds[i].text); break; }
    }

    // Sprint
    static bool injected = false;
    Mod& sp = S.m[3];
    if (sp.en && gameplay) {
        if (S.sprintMode == 0) { if (Pressed(sp.key)) g_sprintOn = !g_sprintOn; }
        else g_sprintOn = Down(sp.key);
    }
    if (!sp.en) g_sprintOn = false;
    bool want = sp.en && gameplay && g_sprintOn && Down(S.fwdKey);
    if (want != injected) { SendKey(S.sprintGameKey, want); injected = want; }
}


static void ReleaseZoom() {
    if (g_zoomSrv) { g_zoomSrv->Release(); g_zoomSrv = nullptr; }
    if (g_zoomTex) { g_zoomTex->Release(); g_zoomTex = nullptr; }
    g_zw = g_zh = 0; g_zfmt = DXGI_FORMAT_UNKNOWN; g_zoomFailed = false;
}

// ---- swapchain resize / fullscreen toggle (F11): drop everything that points at the back buffer first ----
using ResizeFn = HRESULT(__stdcall*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using Resize1Fn = HRESULT(__stdcall*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
static ResizeFn oResize = nullptr;
static Resize1Fn oResize1 = nullptr;
static void ReleaseSwapchainRefs() {
    if (g_ctx) g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
    ReleaseZoom();
    ImGui_ImplDX11_InvalidateDeviceObjects();
    if (g_ctx) g_ctx->Flush();
}
static LRESULT CALLBACK LLMouse(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION && w == WM_MOUSEWHEEL && g_zoomHold && !g_menu) {
        MSLLHOOKSTRUCT* ms = (MSLLHOOKSTRUCT*)l;
        g_wheel += (short)HIWORD(ms->mouseData);
        return 1;   // the game never sees this wheel turn (no hotbar scroll)
    }
    return CallNextHookEx(nullptr, code, w, l);
}
static DWORD WINAPI LLThread(LPVOID) {
    HHOOK hk = SetWindowsHookExW(WH_MOUSE_LL, LLMouse, GetModuleHandleW(nullptr), 0);
    if (!hk) { LogLine("kuro: wheel hook failed"); return 0; }
    g_llOk = true;
    LogLine("kuro: wheel hook ready");
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}

static HRESULT __stdcall hkResize(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    if (g_init) ReleaseSwapchainRefs();
    HRESULT hr = oResize(sc, n, w, h, f, fl);
    if (g_init && SUCCEEDED(hr) && g_dev) MakeRtv(sc);
    return hr;
}
static HRESULT __stdcall hkResize1(IDXGISwapChain3* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl, const UINT* mask, IUnknown* const* q) {
    if (g_init) ReleaseSwapchainRefs();
    HRESULT hr = oResize1(sc, n, w, h, f, fl, mask, q);
    if (g_init && SUCCEEDED(hr) && g_dev) MakeRtv(sc);
    return hr;
}
// The game may also build a brand new device when switching modes: rebuild our objects on it.
static void RebuildForNewDevice(IDXGISwapChain* sc, ID3D11Device* cur) {
    ImGui_ImplDX11_Shutdown();
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
    ReleaseZoom();
    if (g_opaque) { g_opaque->Release(); g_opaque = nullptr; }
    if (g_zoomPS) { g_zoomPS->Release(); g_zoomPS = nullptr; }
    g_zoomShaderTried = false;
    if (g_ctx) { g_ctx->Release(); g_ctx = nullptr; }
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
    g_dev = cur;
    g_dev->GetImmediateContext(&g_ctx);
    ImGui_ImplDX11_Init(g_dev, g_ctx);
    MakeRtv(sc);
    DXGI_SWAP_CHAIN_DESC d{};
    if (SUCCEEDED(sc->GetDesc(&d)) && d.OutputWindow && d.OutputWindow != g_hwnd) {
        g_hwnd = d.OutputWindow;
        if ((WNDPROC)GetWindowLongPtrW(g_hwnd, GWLP_WNDPROC) != KuroWndProc)
            g_oldWndProc = (WNDPROC)SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)KuroWndProc);
    }
    LogLine("kuro: device changed, overlay rebuilt");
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
            std::string sp = "kuro: DX11 overlay ready, settings file: " + SettingsPath();
            LogLine(sp.c_str());
        } else {
            failed = true;
            LogLine("kuro: swapchain is not DX11 (game may be using DX12). Overlay disabled.");
        }
    }
    if (g_init) {
        ID3D11Device* cur = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&cur)) && cur) {
            if (cur != g_dev) RebuildForNewDevice(sc, cur); else cur->Release();
        }
        if (!g_rtv && g_dev) MakeRtv(sc);
    }
    if (g_init && g_rtv && g_dev && g_ctx) {
        auto now = Clock::now();
        float dt = std::chrono::duration<float>(now - g_last).count();
        g_last = now;
        g_frames.push_back(now);
        Trim(g_frames, now);

        memcpy(g_prev, g_cur, sizeof(g_cur));
        for (int k = 1; k < 255; k++) g_cur[k] = (GetAsyncKeyState(k) & 0x8000) != 0;
        bool l = g_cur[VK_LBUTTON], r = g_cur[VK_RBUTTON];
        if (l && !g_lDown) g_lmb.push_back(now);
        if (r && !g_rDown) g_rmb.push_back(now);
        g_lDown = l; g_rDown = r;
        Trim(g_lmb, now); Trim(g_rmb, now);

        DXGI_SWAP_CHAIN_DESC d{};
        sc->GetDesc(&d);
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2((float)d.BufferDesc.Width, (float)d.BufferDesc.Height);
        io.DeltaTime = dt > 0.0001f ? dt : 0.0001f;

        static Clock::time_point lastSave = now;
        if (g_menu && now - lastSave > std::chrono::seconds(5)) { SaveSettings(); lastSave = now; }
        bool focus = GetForegroundWindow() == g_hwnd;
        bool hidden = CursorHidden();
        HandleKeys(io, focus, hidden);
        bool gameplay = focus && !g_menu && (!S.gameplayOnly || hidden);

        io.MouseDrawCursor = g_menu;
        if (g_menu && g_hwnd) {
            POINT pt; RECT rc;
            if (RealCursorPos(&pt) && ScreenToClient(g_hwnd, &pt) && GetClientRect(g_hwnd, &rc) && rc.right > 0 && rc.bottom > 0)
                io.AddMousePosEvent(pt.x * (float)d.BufferDesc.Width / rc.right, pt.y * (float)d.BufferDesc.Height / rc.bottom);
            io.AddMouseButtonEvent(0, l);
            io.AddMouseButtonEvent(1, r);
            if (g_capId == 0) FeedKeys(io);
        } else {
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
            io.AddMouseButtonEvent(0, false);
            io.AddMouseButtonEvent(1, false);
        }

        bool zooming = S.m[6].en && gameplay && Down(S.m[6].key) && S.m[6].key != 0;
        g_zoomHold = zooming;
        int wheel = g_wheel.exchange(0);
        if (zooming && wheel != 0) S.zoom = Clamp(S.zoom * powf(1.12f, wheel / 120.f), 1.2f, 10.f);
        if (!zooming) g_wheel = 0;
        {   // smooth in / out
            float target = zooming ? S.zoom : 1.0f;
            float k = 1.f - expf(-14.f * io.DeltaTime);
            g_zoomCur += (target - g_zoomCur) * k;
            if (!zooming && g_zoomCur < 1.015f) g_zoomCur = 1.0f;
            if (g_menu) g_zoomCur = 1.0f;
        }
        bool zoomReady = g_zoomCur > 1.01f && UpdateZoomCopy(sc);

        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();
        if (zoomReady) {
            float f = g_zoomCur < 1.01f ? 1.01f : g_zoomCur;
            float u0 = 0.5f - 0.5f / f, u1 = 0.5f + 0.5f / f;
            ImDrawList* bg = ImGui::GetBackgroundDrawList();
            bg->AddCallback(ZoomOpaqueCB, nullptr);
            bg->AddImage((ImTextureID)g_zoomSrv, ImVec2(0, 0), io.DisplaySize, ImVec2(u0, u0), ImVec2(u1, u1));
            bg->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
        }
        for (int i = 0; i <= 3; i++) DrawHud(i);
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
    void* resize = vt[13];
    void* resize1 = nullptr;
    { IDXGISwapChain3* sc3 = nullptr;
      if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&sc3)) && sc3) { resize1 = (*(void***)sc3)[39]; sc3->Release(); } }
    sc->Release(); dev->Release(); ctx->Release();
    DestroyWindow(hwnd);
    UnregisterClassA("hud_dummy", wc.hInstance);

    if (MH_Initialize() != MH_OK) { LogLine("kuro: MH_Initialize failed"); return 0; }
    if (MH_CreateHook(present, (void*)hkPresent, (void**)&oPresent) != MH_OK ||
        MH_EnableHook(present) != MH_OK) { LogLine("kuro: hook failed"); return 0; }
    LogLine("kuro: build " KURO_VERSION ": Present hooked");
    { HANDLE t = CreateThread(nullptr, 0, LLThread, nullptr, 0, nullptr); if (t) CloseHandle(t); }
    {
        bool r0 = resize && MH_CreateHook(resize, (void*)hkResize, (void**)&oResize) == MH_OK && MH_EnableHook(resize) == MH_OK;
        bool r1 = resize1 && MH_CreateHook(resize1, (void*)hkResize1, (void**)&oResize1) == MH_OK && MH_EnableHook(resize1) == MH_OK;
        char m[80]; snprintf(m, sizeof(m), "kuro: resize hooks ResizeBuffers=%d ResizeBuffers1=%d", r0, r1);
        LogLine(m);
    }
    // Cursor hooks (optional: if they fail the menu still works from pause / chat screens).
    if (MH_CreateHookApi(L"user32", "SetCursorPos", (void*)hkSetCursorPos, (void**)&oSetCursorPos) == MH_OK &&
        MH_CreateHookApi(L"user32", "ClipCursor", (void*)hkClipCursor, (void**)&oClipCursor) == MH_OK) {
        LogLine("kuro: cursor hooks ready");
        bool a = MH_CreateHookApi(L"user32", "GetCursorPos", (void*)hkGetCursorPos, (void**)&oGetCursorPos) == MH_OK;
        bool b = MH_CreateHookApi(L"user32", "GetRawInputData", (void*)hkGetRawInputData, (void**)&oGetRawInputData) == MH_OK;
        bool c = MH_CreateHookApi(L"user32", "GetRawInputBuffer", (void*)hkGetRawInputBuffer, (void**)&oGetRawInputBuffer) == MH_OK;
        MH_CreateHookApi(L"user32", "GetCursorInfo", (void*)hkGetCursorInfo, (void**)&oGetCursorInfo);
        MH_CreateHookApi(L"user32", "GetPhysicalCursorPos", (void*)hkGetPhysCursorPos, (void**)&oGetPhysCursorPos);
        char msg[96]; snprintf(msg, sizeof(msg), "kuro: mouse-freeze hooks GetCursorPos=%d GetRawInputData=%d GetRawInputBuffer=%d", a, b, c);
        LogLine(msg);
        MH_EnableHook(MH_ALL_HOOKS);
    } else {
        LogLine("kuro: cursor hooks failed");
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        CreateThread(nullptr, 0, Init, nullptr, 0, nullptr);
    }
    return TRUE;
}
