// HUD overlay (FPS / CPS / Ping) for Minecraft Bedrock on Windows.
// Hooks IDXGISwapChain::Present, so it does not depend on game version offsets.
//
// This build carries the Stage 0b cape probe: read-only diagnostics that find
// the game's classes through RTTI (version independent), locate the live
// LocalPlayer / Level / ClientInstance instances, verify Level by calling the
// one signature that still matches (getRuntimeActorList), then log the player
// map and the skin fields. It changes nothing in the game. Every guessed read
// is guarded so a wrong guess cannot crash the game.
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

// ==================== Cape probe (Stage 0b: RTTI) ====================
// Read-only diagnostics. Finds classes by name through the RTTI tables baked
// into the exe (no per-version signatures needed), finds live instances by
// their vtables, then logs the player map and skin fields.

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

// ---- the one signature that still matches: Level::getRuntimeActorList ----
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

// ---- SEH-wrapped call into the game ----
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

// ---- PE sections ----
struct Section { uintptr_t start; size_t size; };
static Section FindSection(const char* want) {
    Section s{0, 0};
    auto* dos = (IMAGE_DOS_HEADER*)g_base;
    if (!g_base || dos->e_magic != IMAGE_DOS_SIGNATURE) return s;
    auto* nt = (IMAGE_NT_HEADERS*)(g_base + dos->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        char nm[9]; memcpy(nm, sec[i].Name, 8); nm[8] = 0;
        if (_stricmp(nm, want) == 0) { s.start = g_base + sec[i].VirtualAddress; s.size = sec[i].Misc.VirtualSize; return s; }
    }
    return s;
}

// ---- RTTI walk: class name -> vtables ----
struct VtInfo { uintptr_t vt; int32_t offset; char cls[96]; };
static VtInfo g_vts[512];
static int g_nVt = 0;
static int g_totalClasses = 0;

static bool NameInteresting(const char* nm) {
    return strstr(nm, "LocalPlayer") || strstr(nm, "ClientInstance") ||
           strstr(nm, "Level") || strstr(nm, "Skin") ||
           strstr(nm, "Player") || strstr(nm, "Packet");
}

static void ScanRTTI() {
    Section rd = FindSection(".rdata");
    if (!rd.start) { PLog("FAIL: no .rdata section"); return; }
    PLog("sections: .rdata [0x%llX .. 0x%llX) size 0x%llX",
        (unsigned long long)rd.start, (unsigned long long)(rd.start + rd.size), (unsigned long long)rd.size);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery((LPCVOID)rd.start, &mbi, sizeof(mbi)))
        PLog("  .rdata state=0x%lX protect=0x%lX regionSize=0x%llX", mbi.State, mbi.Protect, (unsigned long long)mbi.RegionSize);
    uintptr_t rStart = rd.start, rEnd = rd.start + rd.size;
    g_totalClasses = 0; g_nVt = 0;
    uintptr_t nextReport = rStart + 0x800000;
    for (uintptr_t p = rStart + 8; p + 8 <= rEnd; p += 8) {
        if (p >= nextReport) {
            PLog("  rtti scan progress: rva 0x%llX (%d classes, %d kept so far)",
                (unsigned long long)(p - g_base), g_totalClasses, g_nVt);
            nextReport += 0x800000;
        }
        uint64_t col = *(uint64_t*)(p - 8);
        if (col < rStart || col + 24 > rEnd) continue;
        if (*(uint32_t*)col != 1) continue;                       // COL signature (x64)
        if (*(uint32_t*)(col + 20) != (uint32_t)(col - g_base)) continue; // pSelf sanity
        uint32_t tdRva = *(uint32_t*)(col + 12);
        uintptr_t td = g_base + tdRva;
        if (td < rStart || td + 24 > rEnd) continue;
        uint64_t tdvt = *(uint64_t*)td;                            // type_info vtable
        if (!InModule(tdvt)) continue;
        const char* nm = (const char*)(td + 16);
        if ((uintptr_t)nm + 4 >= rEnd) continue;
        if (nm[0] != '.' || nm[1] != '?' || nm[2] != 'A') continue;
        int len = 0;
        while (len < 120 && (uintptr_t)nm + len < rEnd && nm[len]) {
            if (nm[len] < 32 || nm[len] > 126) break;
            len++;
        }
        if (len < 6) continue;
        g_totalClasses++;
        // copy into a bounded, NUL-terminated local buffer BEFORE any CRT call:
        // decorated template names can be long, and *_s functions terminate the
        // process on overrun instead of truncating - that was the stage 3 crash.
        char clsBuf[100];
        int clen = len > 94 ? 94 : len;
        memcpy(clsBuf, nm, clen); clsBuf[clen] = 0;
        if (!NameInteresting(clsBuf) || g_nVt >= 512) continue;
        VtInfo& v = g_vts[g_nVt++];
        v.vt = p;
        v.offset = *(int32_t*)(col + 8);
        memcpy(v.cls, clsBuf, clen + 1);
        PLog("  class %-52s vt rva 0x%llX subobj off %d", v.cls,
            (unsigned long long)(p - g_base), v.offset);
    }
    PLog("RTTI: %d polymorphic classes found, %d interesting vtables kept", g_totalClasses, g_nVt);
}

// ---- instance scan: find live objects by vtable ----
struct Inst { int vtIdx; uintptr_t holder; uintptr_t obj; uintptr_t base; };
static Inst g_inst[1024];
static int g_nInst = 0;

static bool HasClass(int vtIdx, const char* sub) { return strstr(g_vts[vtIdx].cls, sub) != nullptr; }
static int CountClass(const char* sub) {
    int n = 0;
    for (int i = 0; i < g_nInst; i++) if (HasClass(g_inst[i].vtIdx, sub)) n++;
    return n;
}

// The caller guarantees [start, start+size) is committed and readable, so the
// slot read is direct; only the candidate object deref is guarded.
static void ScanRangeForInstances(uintptr_t start, size_t size) {
    for (uintptr_t p = start; p + 8 <= start + size && g_nInst < 1024; p += 8) {
        uint64_t val = *(uint64_t*)p;
        if (val < 0x10000 || val > 0x00007FFFFFFFFFFF || (val & 7)) continue;
        if (InModule((uintptr_t)val)) continue; // game objects live on the heap
        uint64_t vt = 0;
        if (!SafeRead((const void*)val, &vt, 8) || !vt) continue;
        for (int i = 0; i < g_nVt; i++) {
            if (g_vts[i].vt == (uintptr_t)vt) {
                bool dup = false;
                for (int j = 0; j < g_nInst; j++) if (g_inst[j].obj == (uintptr_t)val) { dup = true; break; }
                if (!dup) {
                    Inst& in = g_inst[g_nInst++];
                    in.vtIdx = i; in.holder = p; in.obj = (uintptr_t)val;
                    in.base = (uintptr_t)val - g_vts[i].offset;
                }
                break;
            }
        }
    }
}

static void FindInstances() {
    g_nInst = 0;
    Section data = FindSection(".data");
    Section bss = FindSection(".bss");
    PLog("sections: .data [0x%llX size 0x%llX] .bss [0x%llX size 0x%llX]",
        (unsigned long long)data.start, (unsigned long long)data.size,
        (unsigned long long)bss.start, (unsigned long long)bss.size);
    if (data.start) ScanRangeForInstances(data.start, data.size);
    if (bss.start) ScanRangeForInstances(bss.start, bss.size);
    PLog("instance scan (.data/.bss): %d candidates", g_nInst);
    if (CountClass("LocalPlayer") > 0 && CountClass("Level") > 0) return;
    // fallback: scan every committed private read/write region (heap etc.)
    PLog("some classes missing in static memory; scanning heap regions (slower)...");
    uintptr_t addr = 0x10000;
    while (addr < 0x00007FFFFFFFFFFF && g_nInst < 1024) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi))) break;
        uintptr_t rEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
            (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            ScanRangeForInstances((uintptr_t)mbi.BaseAddress, mbi.RegionSize);
        }
        addr = rEnd > addr ? rEnd : addr + 0x10000;
        if (CountClass("LocalPlayer") > 0 && CountClass("Level") > 0) break;
    }
    PLog("instance scan total: %d candidates", g_nInst);
}

// ---- player map + skin dump (needs confirmed Level) ----
static const uintptr_t kMapOffs[] = {0x4E0, 0x4E8, 0x4F8, 0x960, 0xB68, 0xB98, 0xBF0, 0xBF8,
                                     0xC08, 0x1BC8, 0x1C88, 0x1E98, 0x1EA8, 0x25F0, 0x2608};

static int g_stage = 0;

static void DumpSkinChain(uintptr_t level, uintptr_t lp) {
    // is Level reachable from a LocalPlayer field? (useful for later stages)
    for (uintptr_t off = 0x80; off <= 0x600; off += 8) {
        uint64_t p = 0;
        if (RdU64(lp + off, p) && p == level) { PLog("note: Level also reachable at lp+0x%03X", (unsigned)off); break; }
    }
    // dump LocalPlayer pointer fields for offline analysis
    PLog("LocalPlayer object fields (pointers to vtable-backed objects):");
    for (uintptr_t off = 0x80; off <= 0x600; off += 8) {
        uint64_t p = 0, vt = 0;
        if (RdU64(lp + off, p) && p && RdU64(p, vt) && InModule(vt))
            PLog("  lp+0x%03X -> 0x%llX (vtbl rva 0x%llX)", (unsigned)off,
                (unsigned long long)p, (unsigned long long)(vt - g_base));
    }

    auto mapLooksValid = [&](uint64_t mp, uint64_t& outSize, uint64_t& outFirst) -> bool {
        uint64_t head = 0, size = 0;
        if (!RdU64(mp, head) || !RdU64(mp + 8, size)) return false;
        if (size < 1 || size > 512 || !head) return false;
        uint64_t first = 0;
        if (!RdU64(head, first)) return false;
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
        uintptr_t skinA = node + 32 + 0x80;
        char sid[80];
        PLog("  interp A (PlayerSkin at entry+0x80):");
        if (ReadStr(skinA + 0x00, sid, sizeof(sid))) PLog("    mId = %s", sid); else PLog("    mId unreadable");
        if (ReadStr(skinA + 0x40, sid, sizeof(sid))) PLog("    mFullId = %s", sid);
        LogImage(skinA + 0xA0, "A mSkinImage @+0xA0");
        LogImage(skinA + 0xD0, "A mCapeImage @+0xD0");
        if (ReadStr(skinA + 0x178, sid, sizeof(sid))) PLog("    A mCapeId @+0x178 = %s", sid);
        else PLog("    A mCapeId empty/unreadable");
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
        uint64_t head = 0; RdU64(mapPtr, head);
        if (next == head) break;
        node = next;
    }
}

// Inner body: may use C++ objects freely. The SEH guard lives in ProbeRun()
// because MSVC forbids __try in a function whose locals need unwinding.
static void ProbeRunInner() {
    int& stage = g_stage;
    stage = 1;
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
    // the one signature that matched on 26.60
    uintptr_t hits[8];
    int nRtal = ScanPat("40 53 48 83 EC 30 48 81 C1 10", hits, 8);
    uintptr_t rtal = (nRtal == 1) ? hits[0] : 0;
    PLog("sig RTAL#5 matches=%d%s", nRtal, rtal ? "  (unique)" : "");

    stage = 3;
    PLog("scanning RTTI tables...");
    ScanRTTI();
    if (g_totalClasses == 0) {
        PLog("RTTI_EMPTY: no RTTI classes decoded. Next step would be a targeted memory dump round.");
        PLog("PROBE DONE (stopped: no RTTI)");
        return;
    }

    stage = 4;
    // instance scan, retried until the player is inside a world
    uintptr_t lp = 0;
    int lpVtIdx = -1;
    for (int t = 0; t < 30; t++) { // up to ~150 s
        FindInstances();
        for (int i = 0; i < g_nInst; i++) {
            if (HasClass(g_inst[i].vtIdx, "LocalPlayer") && g_vts[g_inst[i].vtIdx].offset == 0) {
                lp = g_inst[i].obj; lpVtIdx = g_inst[i].vtIdx; break;
            }
        }
        if (lp) break;
        PLog("waiting for local player (join a world)... %ds", t * 5);
        Sleep(5000);
    }
    PLog("LocalPlayer: %s (0x%llX, class %s)", lp ? "found" : "NOT found",
        (unsigned long long)lp, lpVtIdx >= 0 ? g_vts[lpVtIdx].cls : "?");
    for (int i = 0; i < g_nInst; i++)
        if (HasClass(g_inst[i].vtIdx, "ClientInstance"))
            PLog("ClientInstance candidate: 0x%llX (held at rva 0x%llX, class %s, off %d)",
                (unsigned long long)g_inst[i].base, (unsigned long long)(g_inst[i].holder - g_base),
                g_vts[g_inst[i].vtIdx].cls, g_vts[g_inst[i].vtIdx].offset);
    if (!lp) { PLog("PROBE DONE (stopped: no LocalPlayer instance)"); return; }

    stage = 5;
    // validate Level candidates with the unique RTAL sig
    uintptr_t level = 0; int levelVtIdx = -1;
    if (rtal) {
        for (int i = 0; i < g_nInst && !level; i++) {
            if (!HasClass(g_inst[i].vtIdx, "Level")) continue;
            RawVec v{};
            bool ok = CallRTAL((void*)rtal, (void*)g_inst[i].base, &v);
            if (!ok || !v.first || !v.last) { PLog("  level cand 0x%llX (%s): call failed", (unsigned long long)g_inst[i].base, g_vts[g_inst[i].vtIdx].cls); continue; }
            uint64_t cnt = ((uintptr_t)v.last - (uintptr_t)v.first) / 8;
            if (cnt == 0 || cnt > 20000) { PLog("  level cand 0x%llX (%s): implausible count %llu", (unsigned long long)g_inst[i].base, g_vts[g_inst[i].vtIdx].cls, (unsigned long long)cnt); continue; }
            bool hasLP = false;
            for (uint64_t k = 0; k < cnt && k < 512; k++) {
                uint64_t e = 0;
                if (RdU64((uintptr_t)v.first + k * 8, e) && e == lp) { hasLP = true; break; }
            }
            PLog("  level cand 0x%llX (%s): actors=%llu contains LocalPlayer=%s",
                (unsigned long long)g_inst[i].base, g_vts[g_inst[i].vtIdx].cls,
                (unsigned long long)cnt, hasLP ? "YES" : "no");
            if (hasLP) { level = g_inst[i].base; levelVtIdx = g_inst[i].vtIdx; }
        }
    } else PLog("note: RTAL#5 not unique this run; Level cannot be call-verified");
    PLog("Level: %s (0x%llX%s)", level ? "CONFIRMED" : "not confirmed",
        (unsigned long long)level, levelVtIdx >= 0 ? g_vts[levelVtIdx].cls : "");
    if (!level) { PLog("PROBE DONE (stopped: no Level)"); return; }

    stage = 6;
    DumpSkinChain(level, lp);

    stage = 7;
    PLog("SUMMARY: rtti_classes=%d lp=%s level=%s map_done=yes",
        g_totalClasses, lp ? "ok" : "no", level ? "confirmed" : "no");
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
    char dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("USERPROFILE", dir, MAX_PATH);
    bool picked = false;
    if (n > 0 && n < MAX_PATH) {
        strcpy_s(g_probePath, dir); strcat_s(g_probePath, "\\Desktop\\cape_probe.txt");
        FILE* t = nullptr; fopen_s(&t, g_probePath, "w");
        if (t) { picked = true; fclose(t); }
        if (!picked) { strcpy_s(g_probePath, dir); strcat_s(g_probePath, "\\cape_probe.txt"); }
    }
    if (!g_probePath[0]) {
        GetTempPathA(MAX_PATH, g_probePath);
        strcat_s(g_probePath, "cape_probe.txt");
    }
    FILE* t = nullptr; fopen_s(&t, g_probePath, "w");
    if (t) fclose(t);
    PLog("=== cape probe stage 0b (RTTI) ===");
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
