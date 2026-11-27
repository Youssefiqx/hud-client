// Kuro Launcher: Launch button starts Minecraft Bedrock and loads Kuro Client (hud.dll) by itself.
// Settings: export / import your config so a friend gets the same settings.
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <aclapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <commdlg.h>
#include <string>
#include <vector>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")

enum { ID_LAUNCH = 1, ID_SETTINGS = 2, ID_EXPORT = 3, ID_IMPORT = 4, ID_FOLDER = 5, ID_STATUS = 10, ID_NOTE = 11 };
static const UINT WM_STATUS = WM_APP + 1;
static const UINT WM_DONE = WM_APP + 2;

static const COLORREF C_BG = RGB(20, 16, 31), C_ACC = RGB(158, 140, 255), C_PANEL = RGB(58, 47, 102);
static const COLORREF C_TEXT = RGB(235, 230, 255), C_GREY = RGB(160, 152, 200), C_DARK = RGB(20, 14, 40);

static HWND g_wnd = nullptr;
static HFONT g_fontBig = nullptr, g_fontMid = nullptr, g_fontSmall = nullptr;
static HBRUSH g_bgBrush = nullptr;
static bool g_open = false;
static std::atomic<bool> g_busy{false};

// ---------------- paths ----------------
static std::wstring ExeDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s = p;
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}
static std::wstring ConfigDir() {
    wchar_t p[MAX_PATH];
    DWORD n = ExpandEnvironmentStringsW(L"%PUBLIC%\\KuroClient", p, MAX_PATH);
    if (n == 0 || n > MAX_PATH) return L"C:\\Users\\Public\\KuroClient";
    return p;
}
static std::wstring ConfigFile() { return ConfigDir() + L"\\kuro_settings.txt"; }

// ---------------- permissions ----------------
// The game runs in a restricted package: give "ALL APPLICATION PACKAGES" (S-1-15-2-1) access.
static bool Grant(const std::wstring& path, DWORD access, DWORD inherit) {
    PSID sid = nullptr;
    if (!ConvertStringSidToSidW(L"S-1-15-2-1", &sid)) return false;
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = access;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = inherit;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = (LPWSTR)sid;
    PACL oldAcl = nullptr, newAcl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    bool ok = false;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &oldAcl, nullptr, &sd) == ERROR_SUCCESS &&
        SetEntriesInAclW(1, &ea, oldAcl, &newAcl) == ERROR_SUCCESS &&
        SetNamedSecurityInfoW((LPWSTR)path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, newAcl, nullptr) == ERROR_SUCCESS)
        ok = true;
    if (newAcl) LocalFree(newAcl);
    if (sd) LocalFree(sd);
    LocalFree(sid);
    return ok;
}
static void EnsureConfigDir() {
    std::wstring d = ConfigDir();
    CreateDirectoryW(d.c_str(), nullptr);
    Grant(d, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | DELETE, CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE);
}

// ---------------- processes ----------------
static DWORD FindPid(const wchar_t* name) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{sizeof(e)};
    DWORD pid = 0;
    if (Process32FirstW(s, &e)) do {
        if (_wcsicmp(e.szExeFile, name) == 0) { pid = e.th32ProcessID; break; }
    } while (Process32NextW(s, &e));
    CloseHandle(s);
    return pid;
}
static bool HasModule(DWORD pid, const wchar_t* name) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (s == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W e{sizeof(e)};
    bool found = false;
    if (Module32FirstW(s, &e)) do {
        if (_wcsicmp(e.szModule, name) == 0) { found = true; break; }
    } while (Module32NextW(s, &e));
    CloseHandle(s);
    return found;
}
struct WinFind { DWORD pid; bool found; };
static BOOL CALLBACK EnumCb(HWND h, LPARAM lp) {
    WinFind* f = (WinFind*)lp;
    DWORD p = 0; GetWindowThreadProcessId(h, &p);
    if (p == f->pid && IsWindowVisible(h)) { f->found = true; return FALSE; }
    return TRUE;
}
static bool HasWindow(DWORD pid) { WinFind f{pid, false}; EnumWindows(EnumCb, (LPARAM)&f); return f.found; }

// 0 = ok, 1 = access denied, 2 = failed
static int Inject(DWORD pid, const std::wstring& dll) {
    HANDLE p = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED ? 1 : 2;
    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(p, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    int rc = 2;
    if (mem && WriteProcessMemory(p, mem, dll.c_str(), bytes, nullptr)) {
        HANDLE t = CreateRemoteThread(p, nullptr, 0,
            (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"), mem, 0, nullptr);
        if (t) {
            WaitForSingleObject(t, 10000);
            DWORD code = 0; GetExitCodeThread(t, &code);
            rc = code ? 0 : 2;
            CloseHandle(t);
        }
    }
    CloseHandle(p);
    return rc;
}

// ---------------- UI helpers ----------------
static void Status(const std::wstring& s) {
    wchar_t* copy = _wcsdup(s.c_str());
    PostMessageW(g_wnd, WM_STATUS, 0, (LPARAM)copy);
}

static DWORD WINAPI LaunchThread(LPVOID) {
    std::wstring dll = ExeDir() + L"hud.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Status(L"hud.dll is missing. Keep it in the same folder as this launcher.");
        PostMessageW(g_wnd, WM_DONE, 0, 0);
        return 0;
    }
    EnsureConfigDir();
    if (!Grant(dll, GENERIC_READ | GENERIC_EXECUTE, NO_INHERITANCE)) { /* usually already fine */ }

    DWORD pid = FindPid(L"Minecraft.Windows.exe");
    if (!pid) {
        Status(L"Starting Minecraft...");
        ShellExecuteW(nullptr, L"open", L"minecraft:", nullptr, nullptr, SW_SHOWNORMAL);
        for (int i = 0; i < 180 && !pid; i++) { Sleep(500); pid = FindPid(L"Minecraft.Windows.exe"); }
        if (!pid) {
            Status(L"Could not start Minecraft. Open it once yourself, then press Launch again.");
            PostMessageW(g_wnd, WM_DONE, 0, 0);
            return 0;
        }
        Status(L"Waiting for the game to load...");
        for (int i = 0; i < 240 && !HasWindow(pid); i++) Sleep(500);
        Sleep(7000);
    }
    if (HasModule(pid, L"hud.dll")) {
        Status(L"Kuro is already loaded in this game. After an update, close Minecraft completely and press Launch again.");
        PostMessageW(g_wnd, WM_DONE, 0, 0);
        return 0;
    }
    Status(L"Loading Kuro...");
    int rc = Inject(pid, dll);
    if (rc == 0 && HasModule(pid, L"hud.dll")) Status(L"Kuro is ready. Press K in a world to open the menu.");
    else if (rc == 0) Status(L"The game refused Kuro. Try Launch again once the main menu is open.");
    else if (rc == 1) Status(L"Access denied. Close this, right-click it and choose Run as administrator.");
    else Status(L"Could not load Kuro. Open the main menu in the game and press Launch again.");
    PostMessageW(g_wnd, WM_DONE, 0, 0);
    return 0;
}

static bool CopyConfigOut(const std::wstring& dest) {
    return CopyFileW(ConfigFile().c_str(), dest.c_str(), FALSE) != 0;
}
static std::wstring PickFile(bool save) {
    wchar_t buf[MAX_PATH] = L"kuro_config.kuro";
    if (!save) buf[0] = 0;
    OPENFILENAMEW o{sizeof(o)};
    o.hwndOwner = g_wnd;
    o.lpstrFilter = L"Kuro config (*.kuro)\0*.kuro\0All files\0*.*\0";
    o.lpstrFile = buf; o.nMaxFile = MAX_PATH;
    o.lpstrDefExt = L"kuro";
    o.Flags = OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    BOOL ok = save ? GetSaveFileNameW(&o) : GetOpenFileNameW(&o);
    return ok ? std::wstring(buf) : std::wstring();
}
static void DoExport() {
    if (GetFileAttributesW(ConfigFile().c_str()) == INVALID_FILE_ATTRIBUTES) {
        Status(L"No settings saved yet. In game open the menu, change something, close it, then export.");
        return;
    }
    std::wstring dest = PickFile(true);
    if (dest.empty()) return;
    Status(CopyConfigOut(dest) ? L"Config exported. Send that file to your friend." : L"Could not write the file.");
}
static void DoImport() {
    std::wstring src = PickFile(false);
    if (src.empty()) return;
    HANDLE h = CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { Status(L"Could not open that file."); return; }
    DWORD sz = GetFileSize(h, nullptr);
    std::string data;
    if (sz > 0 && sz < 200000) { data.resize(sz); DWORD rd = 0; ReadFile(h, &data[0], sz, &rd, nullptr); data.resize(rd); }
    CloseHandle(h);
    if (data.find("mod ") == std::string::npos || data.find("theme ") == std::string::npos) {
        Status(L"That does not look like a Kuro config file.");
        return;
    }
    EnsureConfigDir();
    CopyFileW(ConfigFile().c_str(), (ConfigFile() + L".bak").c_str(), FALSE);
    if (CopyFileW(src.c_str(), ConfigFile().c_str(), FALSE)) Status(L"Config imported. Press Launch (or restart the game) to use it.");
    else Status(L"Could not save the imported config.");
}

static void Resize() {
    RECT r = {0, 0, 440, g_open ? 400 : 270};
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
    SetWindowPos(g_wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
    int show = g_open ? SW_SHOW : SW_HIDE;
    for (int id : {ID_EXPORT, ID_IMPORT, ID_FOLDER, ID_NOTE}) ShowWindow(GetDlgItem(g_wnd, id), show);
    InvalidateRect(g_wnd, nullptr, TRUE);
}

static HWND MakeBtn(HWND parent, int id, int x, int y, int w, int h, const wchar_t* text) {
    HWND b = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, x, y, w, h, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    SendMessageW(b, WM_SETFONT, (WPARAM)g_fontMid, TRUE);
    return b;
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        g_wnd = h;
        MakeBtn(h, ID_LAUNCH, 40, 90, 360, 60, L"Launch");
        MakeBtn(h, ID_SETTINGS, 40, 162, 360, 38, L"Settings");
        HWND st = CreateWindowExW(0, L"STATIC", L"Ready.", WS_CHILD | WS_VISIBLE | SS_CENTER, 20, 212, 400, 40, h, (HMENU)(INT_PTR)ID_STATUS, nullptr, nullptr);
        SendMessageW(st, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
        MakeBtn(h, ID_EXPORT, 40, 262, 360, 34, L"Export config");
        MakeBtn(h, ID_IMPORT, 40, 302, 360, 34, L"Import config");
        MakeBtn(h, ID_FOLDER, 40, 342, 360, 34, L"Open config folder");
        HWND nt = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 0, 0, h, (HMENU)(INT_PTR)ID_NOTE, nullptr, nullptr);
        (void)nt;
        for (int id : {ID_EXPORT, ID_IMPORT, ID_FOLDER, ID_NOTE}) ShowWindow(GetDlgItem(h, id), SW_HIDE);
        return 0;
    }
    case WM_ERASEBKGND: {
        RECT r; GetClientRect(h, &r);
        FillRect((HDC)w, &r, g_bgBrush);
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        SetBkMode(dc, TRANSPARENT);
        SelectObject(dc, g_fontBig);
        SetTextColor(dc, C_ACC);
        RECT t = {0, 16, 440, 60};
        DrawTextW(dc, L"KURO CLIENT", -1, &t, DT_CENTER | DT_SINGLELINE);
        SelectObject(dc, g_fontSmall);
        SetTextColor(dc, C_GREY);
        RECT t2 = {0, 56, 440, 80};
        DrawTextW(dc, L"Minecraft Bedrock  -  launcher v5.4", -1, &t2, DT_CENTER | DT_SINGLELINE);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w;
        SetTextColor(dc, C_GREY);
        SetBkColor(dc, C_BG);
        return (LRESULT)g_bgBrush;
    }
    case WM_DRAWITEM: {
        DRAWITEMSTRUCT* d = (DRAWITEMSTRUCT*)l;
        bool launch = d->CtlID == ID_LAUNCH;
        bool down = (d->itemState & ODS_SELECTED) != 0;
        bool dis = (d->itemState & ODS_DISABLED) != 0;
        COLORREF fill = launch ? C_ACC : C_PANEL;
        if (down) fill = launch ? RGB(130, 112, 230) : RGB(80, 66, 140);
        if (dis) fill = RGB(50, 44, 72);
        HBRUSH br = CreateSolidBrush(fill);
        HPEN pen = CreatePen(PS_SOLID, 1, fill);
        FillRect(d->hDC, &d->rcItem, g_bgBrush);
        HGDIOBJ ob = SelectObject(d->hDC, br), op = SelectObject(d->hDC, pen);
        RoundRect(d->hDC, d->rcItem.left, d->rcItem.top, d->rcItem.right, d->rcItem.bottom, 14, 14);
        SelectObject(d->hDC, ob); SelectObject(d->hDC, op);
        DeleteObject(br); DeleteObject(pen);
        wchar_t txt[64]; GetWindowTextW(d->hwndItem, txt, 64);
        SetBkMode(d->hDC, TRANSPARENT);
        SetTextColor(d->hDC, dis ? C_GREY : (launch ? C_DARK : C_TEXT));
        SelectObject(d->hDC, launch ? g_fontBig : g_fontMid);
        RECT r = d->rcItem;
        DrawTextW(d->hDC, txt, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_LAUNCH:
            if (!g_busy.exchange(true)) {
                EnableWindow(GetDlgItem(h, ID_LAUNCH), FALSE);
                HANDLE t = CreateThread(nullptr, 0, LaunchThread, nullptr, 0, nullptr);
                if (t) CloseHandle(t);
            }
            break;
        case ID_SETTINGS: g_open = !g_open; Resize(); break;
        case ID_EXPORT: DoExport(); break;
        case ID_IMPORT: DoImport(); break;
        case ID_FOLDER:
            EnsureConfigDir();
            ShellExecuteW(nullptr, L"open", ConfigDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        return 0;
    case WM_STATUS: {
        wchar_t* s = (wchar_t*)l;
        SetWindowTextW(GetDlgItem(h, ID_STATUS), s);
        free(s);
        return 0;
    }
    case WM_DONE:
        g_busy = false;
        EnableWindow(GetDlgItem(h, ID_LAUNCH), TRUE);
        InvalidateRect(GetDlgItem(h, ID_LAUNCH), nullptr, TRUE);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE, LPSTR, int) {
    g_bgBrush = CreateSolidBrush(C_BG);
    g_fontBig = CreateFontW(-30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_fontMid = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_fontSmall = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hi;
    wc.lpszClassName = L"KuroLauncher";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_bgBrush;
    RegisterClassW(&wc);
    RECT r = {0, 0, 440, 270};
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
    HWND h = CreateWindowExW(0, L"KuroLauncher", L"Kuro Launcher", WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, hi, nullptr);
    ShowWindow(h, SW_SHOW);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
