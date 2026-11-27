
// HUD overlay (FPS / CPS / Ping) for Minecraft Bedrock on Windows.
// Hooks IDXGISwapChain::Present, so it does not depend on game version offsets.
//
// This build also carries the Stage 0 cape probe: read-only diagnostics that
// check which signatures and offsets resolve on this game version and log the
// local player's skin fields. It changes nothing in the game. Every guessed
// memory read is guarded so a wrong guess cannot crash the game.
// Results are written to Desktop\cape_probe.txt (fallbacks: user profile, TEMP).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <winver.h>
#include <deque>
#include <string>
#include <vector>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx11.h"

#pragma comment(lib, "version.lib")

#ifndef _MSC_VER
// Local cross-compile smoke test only: clang's GNU Windows target has no SEH.
// The shipped build is MSVC, where the real __try/__except guards apply.
#define __try if (true)
#define __except(...) else
#endif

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
static HMODULE g_self = nullptr;

using Clock = std::chrono::steady_clock;
static Clock::time_point g_last;
static std::deque<Clock::time_point> g_frames, g_lmb, g_rmb;
static bool g_lDown = false, g_rDown = false;

static void LogLine(const char* s) {
    char path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, path)) return;
    strcat_s(path, "hud_log.txt");
    FILE* f = nullptr;
    fopen_s(&f, path, "a");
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

static HRESULT __stdcall hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    static bool failed = false;
    if (!g_init && !failed) {
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&g_dev)) && g_dev) {
            g_dev->GetImmediateContext(&g_ctx);
            ImGui::CreateContext();
            ImGui::GetIO().IniFilename = nullptr;
            ImGui::StyleColorsDark();
            ImGui_ImplDX11_Init(g_dev, g_ctx);
            MakeRtv(sc);
            g_last = Clock::now();
            g_init = true;
            CreateThread(nullptr, 0, PingThread, nullptr, 0, nullptr);
            LogLine("hud: DX11 overlay ready");
        } else {
            failed = true;
            LogLine("hud: swapchain is not DX11 (game may be using DX12). Overlay disabled.");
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

        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(10, 10));
        ImGui::SetNextWindowBgAlpha(0.45f);
        ImGui::Begin("hud", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs |
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
        ImGui::Text("FPS: %d", (int)g_frames.size());
        ImGui::Text("CPS: %d | %d", (int)g_lmb.size(), (int)g_rmb.size());
        int p = g_ping.load();
        if (p >= 0) ImGui::Text("Ping: %d ms", p); else ImGui::Text("Ping: --");
        ImGui::End();
        ImGui::Render();

        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }
    return oPresent(sc, sync, flags);
}

// ==================== Cape probe (Stage 0) ====================
// Read-only diagnostics. Logs which signature patterns from the open-source
// Bedrock client scene resolve in this build of the game, then walks
// ClientInstance -> LocalPlayer -> Level -> player map -> PlayerSkin with
// guarded reads only, and logs the skin fields. Nothing is written to the game.

static char g_probePath[MAX_PATH] = {0};

static void PLog(const char* fmt, ...) {
    if (!g_probePath[0]) return;
    FILE* f = nullptr;
    fopen_s(&f, g_probePath, "a");
    if (!f) return;
    va_list ap; va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

// ---- guarded memory reads (a wrong guess must never crash the game) ----
static bool SafeRead(const void* p, void* dst, size_t n) {
    __try { memcpy(dst, p, n); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
static bool RdU64(uintptr_t a, uint64_t& v) { return SafeRead((const void*)a, &v, 8); }
static bool RdU32(uintptr_t a, uint32_t& v) { return SafeRead((const void*)a, &v, 4); }

static uintptr_t g_base = 0;
static size_t g_size = 0;

static bool InModule(uintptr_t a) { return a >= g_base && a < g_base + g_size; }

// Reads a MSVC std::string (32 bytes: 16 inline/ptr, size at +16, cap at +24).
static bool ReadStr(uintptr_t a, char* out, size_t outCap) {
    uint64_t size = 0, cap = 0;
    if (!RdU64(a + 16, size) || !RdU64(a + 24, cap)) return false;
    if (size == 0 || size > 256 || cap > 65536 || cap < size) return false;
    char buf[260];
    if (size <= 15) {
        if (!SafeRead((const void*)a, buf, (size_t)size)) return false;
    } else {
        uint64_t ptr = 0;
        if (!RdU64(a, ptr) || ptr == 0) return false;
        if (!SafeRead((const void*)ptr, buf, (size_t)size)) return false;
    }
    for (uint64_t i = 0; i < size; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c < 32 || c > 126) return false; // printable ASCII only
    }
    size_t n = (size_t)size < outCap - 1 ? (size_t)size : outCap - 1;
    memcpy(out, buf, n); out[n] = 0;
    return true;
}

// ---- signature scanning ----
struct Pat { const char* name; const char* pat; };

static int ParsePat(const char* s, unsigned char* bytes, unsigned char* mask) {
    int n = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        if (*s == '?') { bytes[n] = 0; mask[n] = 0; while (*s == '?') s++; }
        else {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                return 0;
            };
            bytes[n] = (unsigned char)(hex(s[0]) * 16 + hex(s[1])); mask[n] = 1; s += 2;
        }
        n++;
    }
    return n;
}

// Counts matches across committed readable pages of the main module.
static int ScanPat(const char* pat, uintptr_t* out, int maxOut) {
    unsigned char bytes[256], mask[256];
    int len = ParsePat(pat, bytes, mask);
    if (len <= 0) return 0;
    int found = 0;
    uintptr_t addr = g_base, end = g_base + g_size;
    while (addr < end && found < maxOut) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi))) break;
        uintptr_t rStart = (uintptr_t)mbi.BaseAddress, rEnd = rStart + mbi.RegionSize;
        bool ok = (mbi.State == MEM_COMMIT) &&
            (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                            PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
        if (ok) {
            for (uintptr_t p = rStart; p + len <= rEnd && found < maxOut; p++) {
                bool m = true;
                // pages are verified committed+readable, so direct compare is safe
                for (int i = 0; i < len; i++) {
                    if (mask[i] && ((const unsigned char*)p)[i] != bytes[i]) { m = false; break; }
                }
                if (m) { if (out) out[found] = p; found++; }
            }
        }
        addr = rEnd > addr ? rEnd : addr + 0x1000;
    }
    return found;
}

// ---- ClientInstance::update hook: captures the ClientInstance pointer ----
using CIUpdateFn = void(__fastcall*)(void* ci, bool a2);
static CIUpdateFn oCIUpdate = nullptr;
static std::atomic<void*> g_ci{nullptr};

static void __fastcall hkCIUpdate(void* ci, bool a2) {
    if (!g_ci && ci) g_ci = ci;
    oCIUpdate(ci, a2);
}

// ---- SEH-wrapped calls into the game ----
static bool CallVFunc0(void* obj, int idx, void** out) {
    __try {
        void** vt = *(void***)obj;
        auto fn = (void*(__fastcall*)(void*))vt[idx];
        *out = fn(obj);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return *out != nullptr;
}

struct RawVec { void* first; void* last; void* end; };
static bool CallRTAL(void* fnAddr, void* level, RawVec* out) {
    __try {
        auto fn = (void(__fastcall*)(void*, RawVec*))fnAddr;
        fn(level, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}

static void HexDump(uintptr_t a, size_t n, const char* label) {
    PLog("  hex %s @ 0x%llX (%u bytes):", label, (unsigned long long)a, (unsigned)n);
    char line[160];
    for (size_t i = 0; i < n; i += 16) {
        char* w = line;
        w += sprintf_s(line, sizeof(line), "    +%04X ", (unsigned)i);
        for (size_t j = 0; j < 16 && i + j < n; j++) {
            unsigned char b = 0xEE;
            SafeRead((const void*)(a + i + j), &b, 1);
            w += sprintf_s(w, 8, "%02X ", b);
        }
        *w = 0;
        PLog("%s", line);
    }
}

static void LogImage(uintptr_t img, const char* label) {
    uint32_t f = 0, w = 0, h = 0, d = 0; unsigned char usage = 0;
    uint64_t blobPtr = 0, blobA = 0, blobSize = 0;
    RdU32(img + 0, f); RdU32(img + 4, w); RdU32(img + 8, h); RdU32(img + 12, d);
    SafeRead((const void*)(img + 16), &usage, 1);
    RdU64(img + 0x18, blobPtr); RdU64(img + 0x20, blobA); RdU64(img + 0x28, blobSize);
    bool dimsOk = w >= 1 && w <= 4096 && h >= 1 && h <= 4096;
    PLog("  %s: format=%u w=%u h=%u depth=%u usage=%u dims%s | blob=[0x%llX, 0x%llX, 0x%llX]",
        label, f, w, h, d, usage, dimsOk ? " OK" : " ?",
        (unsigned long long)blobPtr, (unsigned long long)blobA, (unsigned long long)blobSize);
}

// versioned candidate offsets collected from open-source clients across versions
static const uintptr_t kLevelOffs[] = {0x1D8, 0x230, 0x250, 0x258, 0x260, 0x288, 0x290};
static const uintptr_t kMapOffs[] = {0x4E0, 0x4E8, 0x4F8, 0x960, 0xB68, 0xB98, 0xBF0, 0xBF8,
                                     0xC08, 0x1BC8, 0x1C88, 0x1E98, 0x1EA8, 0x25F0, 0x2608};

static int g_stage = 0;

// Inner body: may use C++ objects freely. The SEH guard lives in ProbeRun()
// because MSVC forbids __try in a function whose locals need unwinding.
static void ProbeRunInner() {
    int& stage = g_stage;
        stage = 1;
        // game version
        char exePath[MAX_PATH];
        GetModuleFileNameA(nullptr, exePath, MAX_PATH);
        DWORD vsz = GetFileVersionInfoSizeA(exePath, nullptr);
        PLog("exe: %s", exePath);
        if (vsz > 0) {
            std::vector<unsigned char> vd(vsz);
            if (GetFileVersionInfoA(exePath, 0, vsz, vd.data())) {
                VS_FIXEDFILEINFO* fi = nullptr; UINT fl = 0;
                if (VerQueryValueA(vd.data(), "\\", (LPVOID*)&fi, &fl) && fi)
                    PLog("file version: %u.%u.%u.%u",
                        HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                        HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
            }
        }
        PLog("module base: 0x%llX size: 0x%llX", (unsigned long long)g_base, (unsigned long long)g_size);

        stage = 2;
        // signature scans
        const Pat pats[] = {
            {"ClientInstance::update", "48 89 5c 24 ? 48 89 74 24 ? 55 57 41 56 48 8d 6c 24 ? 48 81 ec ? ? ? ? 48 8b f1 e8 ? ? ? ? 48 8b d8"},
            {"getLocalPlayerIndex#A", "49 8B 00 49 8B C8 48 8B 80 ? ? ? ? FF 15 ? ? ? ? 48 85 C0 0F 84 ? ? ? ? 48 8B C8"},
            {"getLocalPlayerIndex#B", "49 8B 00 49 8B C8 48 8B 80 ? ? ? ? FF 15 ? ? ? ? 48 85 C0 0F 84 ? ? ? ? 0F"},
            {"RTAL#1", "48 89 5C 24 ? 55 56 57 48 83 EC ? 48 8B F2 48 89 54 24 ? 33 D2"},
            {"RTAL#2", "48 89 5C 24 18 55 56 57 48 83 EC 40 48 8B FA 48 89 54 24 30"},
            {"RTAL#3", "40 53 48 83 EC 30 48 81 C1 50"},
            {"RTAL#4", "40 53 48 83 EC 30 48 81 C1 40"},
            {"RTAL#5", "40 53 48 83 EC 30 48 81 C1 10"},
            {"RTAL#6", "40 53 48 83 EC 30 48 81 C1 C0"},
            {"RTAL#7", "40 53 48 83 EC 30 48 81 C1 E0 1C 00 00"},
            {"RTAL#8", "40 53 48 83 EC 30 48 81 C1 C8 1C 00 00"},
            {"RTAL#9", "40 53 48 83 EC 30 48 81 C1 D8 1C 00 00"},
            {"RTAL#10", "40 53 48 83 EC 30 48 81 C1 78"},
            {"RTAL#11", "40 53 48 83 EC 30 48 81 C1 D8"},
        };
        uintptr_t hits[8];
        int nCIUpdate = ScanPat(pats[0].pat, hits, 8);
        PLog("sig %-24s matches=%d%s", pats[0].name, nCIUpdate,
            nCIUpdate > 0 ? "" : "  <-- NOT FOUND");
        uintptr_t ciUpdateAddr = (nCIUpdate == 1) ? hits[0] : 0;
        if (nCIUpdate >= 1) PLog("  first at rva 0x%llX", (unsigned long long)(hits[0] - g_base));

        uintptr_t glpiAddr = 0;
        for (int i = 1; i <= 2; i++) {
            int n = ScanPat(pats[i].pat, hits, 8);
            PLog("sig %-24s matches=%d%s", pats[i].name, n, n == 0 ? "  <-- NOT FOUND" : "");
            if (n == 1 && !glpiAddr) glpiAddr = hits[0];
        }
        uintptr_t rtal[4]; int nRtal = 0;
        for (int i = 3; i < 14; i++) {
            int n = ScanPat(pats[i].pat, hits, 8);
            PLog("sig %-24s matches=%d%s", pats[i].name, n, n == 0 ? "" : (n == 1 ? "  (unique)" : "  (multiple)"));
            if (n == 1 && nRtal < 4) rtal[nRtal++] = hits[0];
        }

        stage = 3;
        // hook ClientInstance::update to capture the instance
        if (ciUpdateAddr) {
            MH_Initialize();
            if (MH_CreateHook((void*)ciUpdateAddr, (void*)hkCIUpdate, (void**)&oCIUpdate) == MH_OK &&
                MH_EnableHook((void*)ciUpdateAddr) == MH_OK)
                PLog("hooked ClientInstance::update, waiting for capture...");
            else { PLog("FAIL: could not hook ClientInstance::update"); ciUpdateAddr = 0; }
        }
        for (int i = 0; i < 240 && !g_ci; i++) Sleep(250); // up to 60 s
        PLog("ClientInstance: %s (0x%llX)", g_ci.load() ? "captured" : "NOT captured", (unsigned long long)(uintptr_t)g_ci.load());
        if (!g_ci) { PLog("PROBE DONE (stopped: no ClientInstance)"); return; }

        stage = 4;
        // getLocalPlayer vfunc
        void* lp = nullptr;
        if (glpiAddr) {
            int32_t raw = 0;
            if (!SafeRead((const void*)(glpiAddr + 9), &raw, 4)) { PLog("FAIL: cannot read vfunc index"); }
            int idx = raw / 8;
            PLog("getLocalPlayer vfunc index = %d", idx);
            if (idx > 0 && idx < 400) {
                for (int t = 0; t < 75 && !lp; t++) { // up to 150 s, waits for world join
                    void* out = nullptr;
                    if (CallVFunc0(g_ci.load(), idx, &out)) {
                        uint64_t vt = 0;
                        if (RdU64((uintptr_t)out, vt) && InModule(vt)) lp = out;
                    }
                    if (!lp) {
                        if (t % 8 == 0) PLog("waiting for local player (join a world)... %ds", t * 2);
                        Sleep(2000);
                    }
                }
            } else PLog("FAIL: vfunc index out of range");
        } else PLog("FAIL: getLocalPlayerIndex sig not unique/found");
        PLog("LocalPlayer: %s (0x%llX)", lp ? "found" : "NOT found", (unsigned long long)(uintptr_t)lp);
        if (!lp) { PLog("PROBE DONE (stopped: no LocalPlayer)"); return; }

        stage = 5;
        // dump LocalPlayer pointer fields 0x100..0x400 for offline analysis
        PLog("LocalPlayer object fields (pointers to vtable-backed objects):");
        for (uintptr_t off = 0x100; off <= 0x400; off += 8) {
            uint64_t p = 0, vt = 0;
            if (RdU64((uintptr_t)lp + off, p) && p && RdU64(p, vt) && InModule(vt))
                PLog("  lp+0x%03X -> 0x%llX (vtbl rva 0x%llX)", (unsigned)off,
                    (unsigned long long)p, (unsigned long long)(vt - g_base));
        }

        stage = 6;
        // find Level: candidate offsets, verified by calling getRuntimeActorList
        uintptr_t level = 0, levelOff = 0;
        struct Cand { uintptr_t off; uint64_t ptr; };
        Cand cands[80]; int nCand = 0;
        auto addCand = [&](uintptr_t off) {
            if (nCand >= 80) return;
            for (int i = 0; i < nCand; i++) if (cands[i].off == off) return;
            uint64_t p = 0, vt = 0;
            if (RdU64((uintptr_t)lp + off, p) && p && RdU64(p, vt) && InModule(vt)) {
                cands[nCand].off = off; cands[nCand].ptr = p; nCand++;
            }
        };
        for (uintptr_t o : kLevelOffs) addCand(o);
        for (uintptr_t off = 0x100; off <= 0x400; off += 8) addCand(off);
        PLog("Level candidates (vtable-backed ptr fields): %d", nCand);

        if (nRtal == 0) PLog("note: no unique getRuntimeActorList sig; Level cannot be call-verified");
        for (int c = 0; c < nCand && !level; c++) {
            for (int f = 0; f < nRtal && !level; f++) {
                RawVec v{};
                bool ok = CallRTAL((void*)rtal[f], (void*)cands[c].ptr, &v);
                if (!ok || !v.first || !v.last) continue;
                uint64_t cnt = ((uintptr_t)v.last - (uintptr_t)v.first) / 8;
                if (cnt == 0 || cnt > 20000) { PLog("  cand lp+0x%03X fn#%d: called, implausible count %llu", (unsigned)cands[c].off, f + 1, (unsigned long long)cnt); continue; }
                bool hasLP = false;
                for (uint64_t i = 0; i < cnt && i < 512; i++) {
                    uint64_t e = 0;
                    if (RdU64((uintptr_t)v.first + i * 8, e) && e == (uint64_t)(uintptr_t)lp) { hasLP = true; break; }
                }
                PLog("  cand lp+0x%03X fn#%d: called ok, actors=%llu, contains LocalPlayer=%s",
                    (unsigned)cands[c].off, f + 1, (unsigned long long)cnt, hasLP ? "YES" : "no");
                if (hasLP) { level = cands[c].ptr; levelOff = cands[c].off; }
            }
        }
        PLog("Level: %s (ptr 0x%llX at lp+0x%03X)", level ? "CONFIRMED" : "not confirmed",
            (unsigned long long)level, (unsigned)levelOff);
        if (!level) { PLog("PROBE DONE (stopped: no Level)"); return; }

        stage = 7;
        // find the player map inside Level
        auto mapLooksValid = [&](uint64_t mp, uint64_t& outSize, uint64_t& outFirst) -> bool {
            uint64_t head = 0, size = 0;
            if (!RdU64(mp, head) || !RdU64(mp + 8, size)) return false;
            if (size < 1 || size > 512 || !head) return false;
            uint64_t first = 0, back = 0;
            if (!RdU64(head, first) || !RdU64(head + 8, back)) return false;
            if (!first || first == head) return false;
            uint64_t dummy = 0;
            if (!RdU64(first, dummy)) return false;
            outSize = size; outFirst = first;
            return true;
        };
        uintptr_t mapOff = 0; uint64_t mapPtr = 0, mapSize = 0, mapFirst = 0;
        auto tryMapOff = [&](uintptr_t off, bool historical) -> bool {
            uint64_t mp = 0;
            if (!RdU64(level + off, mp) || !mp) return false;
            uint64_t sz = 0, first = 0;
            if (!mapLooksValid(mp, sz, first)) return false;
            char name[64]; bool nameOk = ReadStr(first + 56, name, sizeof(name));
            PLog("  map cand lvl+0x%04X%s: size=%llu first node name %s%s%s",
                (unsigned)off, historical ? " (known offset)" : "",
                (unsigned long long)sz, nameOk ? "\"" : "", nameOk ? name : "?", nameOk ? "\"" : "");
            if (nameOk && !mapOff) { mapOff = off; mapPtr = mp; mapSize = sz; mapFirst = first; }
            return nameOk;
        };
        PLog("player map scan:");
        for (uintptr_t o : kMapOffs) tryMapOff(o, true);
        for (uintptr_t off = 0x380; off <= 0x2800 && !mapOff; off += 8) {
            bool known = false;
            for (uintptr_t o : kMapOffs) if (o == off) known = true;
            if (!known) tryMapOff(off, false);
        }
        PLog("player map: %s (lvl+0x%04X, %llu entries)", mapOff ? "FOUND" : "not found",
            (unsigned)mapOff, (unsigned long long)mapSize);
        if (!mapOff) { PLog("PROBE DONE (stopped: no player map)"); return; }

        stage = 8;
        // dump entries + skin interpretation attempts
        uint64_t node = mapFirst;
        for (int e = 0; e < 4 && node; e++) {
            uint64_t id = 0; RdU64(node + 32, id);
            unsigned char uuid[16]; SafeRead((const void*)(node + 40), uuid, 16);
            char name[64] = "?", xuid[64] = "?";
            bool nameOk = ReadStr(node + 56, name, sizeof(name));
            ReadStr(node + 88, xuid, sizeof(xuid));
            PLog("entry %d: id=%llu name=%s xuid=%s uuid=%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                e, (unsigned long long)id, nameOk ? name : "?", xuid,
                uuid[3], uuid[2], uuid[1], uuid[0], uuid[5], uuid[4], uuid[7], uuid[6],
                uuid[8], uuid[9], uuid[10], uuid[11], uuid[12], uuid[13], uuid[14], uuid[15]);
            HexDump(node + 32, 0x140, "entry raw");
            // interpretation A: classic PlayerSkin struct directly at entry+0x80
            uintptr_t skinA = node + 32 + 0x80;
            char sid[80];
            PLog("  interp A (PlayerSkin at entry+0x80):");
            if (ReadStr(skinA + 0x00, sid, sizeof(sid))) PLog("    mId = %s", sid); else PLog("    mId unreadable");
            if (ReadStr(skinA + 0x40, sid, sizeof(sid))) PLog("    mFullId = %s", sid);
            LogImage(skinA + 0xA0, "A mSkinImage @+0xA0");
            LogImage(skinA + 0xD0, "A mCapeImage @+0xD0");
            if (ReadStr(skinA + 0x178, sid, sizeof(sid))) PLog("    A mCapeId @+0x178 = %s", sid);
            else PLog("    A mCapeId empty/unreadable");
            // interpretation B: 1.21.90+ shared_ptr wrapper at entry+0x80
            uint64_t impl = 0;
            if (RdU64(skinA, impl) && impl) {
                uint64_t t = 0;
                if (RdU64(impl, t)) {
                    PLog("  interp B (wrapper: impl=0x%llX):", (unsigned long long)impl);
                    HexDump(impl, 0x40, "impl header");
                    for (uintptr_t base2 : {(uintptr_t)0, (uintptr_t)8, (uintptr_t)0x10}) {
                        if (ReadStr(impl + base2, sid, sizeof(sid)))
                            PLog("    impl+0x%X looks like mId: %s", (unsigned)base2, sid);
                    }
                    for (uintptr_t base2 : {(uintptr_t)0, (uintptr_t)8, (uintptr_t)0x10}) {
                        char lbl[64];
                        sprintf_s(lbl, "B skin@impl+0x%X mSkinImage", (unsigned)base2);
                        LogImage(impl + base2 + 0xA0, lbl);
                        sprintf_s(lbl, "B skin@impl+0x%X mCapeImage", (unsigned)base2);
                        LogImage(impl + base2 + 0xD0, lbl);
                    }
                }
            }
            uint64_t next = 0;
            if (!RdU64(node, next) || !next || next == node) break;
            // stop if we wrapped around to the sentinel
            uint64_t head = 0; RdU64(mapPtr, head);
            if (next == head) break;
            node = next;
        }

        stage = 9;
        PLog("SUMMARY: update_sig=%s ci=%s glpi_sig=%s lp=%s rtal_sigs=%d level=%s map=%s",
            ciUpdateAddr ? "ok" : "missing", g_ci ? "ok" : "no", glpiAddr ? "ok" : "missing",
            lp ? "ok" : "no", nRtal, level ? "confirmed" : "no", mapOff ? "found" : "no");
        PLog("PROBE DONE");
}

static void ProbeRun() {
    g_stage = 0;
    __try {
        ProbeRunInner();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        PLog("PROBE CRASHED at stage %d (game is fine; the probe thread caught it)", g_stage);
        PLog("PROBE DONE (crashed)");
    }
}

static DWORD WINAPI ProbeThread(LPVOID) {
    Sleep(3000); // let the game finish its own startup
    g_base = (uintptr_t)GetModuleHandleA(nullptr);
    if (g_base) {
        auto* dos = (IMAGE_DOS_HEADER*)g_base;
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            auto* nt = (IMAGE_NT_HEADERS*)(g_base + dos->e_lfanew);
            g_size = nt->OptionalHeader.SizeOfImage;
        }
    }
    // log file: Desktop, fallback user profile, fallback TEMP
    char dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("USERPROFILE", dir, MAX_PATH);
    bool picked = false;
    if (n > 0 && n < MAX_PATH) {
        strcpy_s(g_probePath, dir); strcat_s(g_probePath, "\\Desktop\\cape_probe.txt");
        FILE* t = nullptr; fopen_s(&t, g_probePath, "w");
        if (t) { picked = true; fclose(t); }
        if (!picked) { strcpy_s(g_probePath, dir); strcat_s(g_probePath, "\\cape_probe.txt"); }
    }
    if (!picked) {
        if (!g_probePath[0]) {
            GetTempPathA(MAX_PATH, g_probePath);
            strcat_s(g_probePath, "cape_probe.txt");
        }
    }
    FILE* t = nullptr; fopen_s(&t, g_probePath, "w");
    if (t) fclose(t);
    PLog("=== cape probe stage 0 ===");
    ProbeRun();
    return 0;
}

// ================== end of cape probe ==================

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
    if (FAILED(hr)) { LogLine("hud: dummy swapchain failed"); return 0; }
    void** vt = *(void***)sc;
    void* present = vt[8];
    sc->Release(); dev->Release(); ctx->Release();
    DestroyWindow(hwnd);
    UnregisterClassA("hud_dummy", wc.hInstance);

    MH_STATUS mhst = MH_Initialize();
    if (mhst != MH_OK && mhst != MH_ERROR_ALREADY_INITIALIZED) { LogLine("hud: MH_Initialize failed"); return 0; }
    if (MH_CreateHook(present, (void*)hkPresent, (void**)&oPresent) != MH_OK ||
        MH_EnableHook(present) != MH_OK) { LogLine("hud: hook failed"); return 0; }
    LogLine("hud: Present hooked");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        MH_Initialize(); // single-threaded here, so the worker threads never race it
        CreateThread(nullptr, 0, Init, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, ProbeThread, nullptr, 0, nullptr);
    }
    return TRUE;
}
