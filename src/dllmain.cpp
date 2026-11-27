// HUD overlay (FPS / CPS / Ping) for Minecraft Bedrock on Windows.
// Hooks IDXGISwapChain::Present, so it does not depend on game version offsets.
// Display only. No game memory is read or written.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <deque>
#include <string>
#include <atomic>
#include <chrono>
#include <cstdio>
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

    if (MH_Initialize() != MH_OK) { LogLine("hud: MH_Initialize failed"); return 0; }
    if (MH_CreateHook(present, (void*)hkPresent, (void**)&oPresent) != MH_OK ||
        MH_EnableHook(present) != MH_OK) { LogLine("hud: hook failed"); return 0; }
    LogLine("hud: Present hooked");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        CreateThread(nullptr, 0, Init, nullptr, 0, nullptr);
    }
    return TRUE;
}
