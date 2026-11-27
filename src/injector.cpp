// Injects hud.dll into a running Minecraft (Bedrock). Start the game first, then run this.
#include <windows.h>
#include <tlhelp32.h>
#include <aclapi.h>
#include <sddl.h>
#include <cstdio>
#include <cstdlib>
#include <string>

static DWORD FindPid(const wchar_t* name) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e{sizeof(e)};
    DWORD pid = 0;
    if (Process32FirstW(s, &e)) do {
        if (_wcsicmp(e.szExeFile, name) == 0) { pid = e.th32ProcessID; break; }
    } while (Process32NextW(s, &e));
    CloseHandle(s);
    return pid;
}

// Bedrock is a packaged app: it can only load DLLs that "ALL APPLICATION PACKAGES" may read.
static bool GrantAppPackages(const std::wstring& path) {
    PSID sid = nullptr;
    if (!ConvertStringSidToSidW(L"S-1-15-2-1", &sid)) return false;
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = GENERIC_READ | GENERIC_EXECUTE;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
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

int wmain(int argc, wchar_t** argv) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dll = exe;
    dll = dll.substr(0, dll.find_last_of(L"\\/") + 1) + L"hud.dll";
    if (argc > 1) dll = argv[1];
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) { wprintf(L"hud.dll not found next to injector.exe\n"); system("pause"); return 1; }
    if (!GrantAppPackages(dll)) wprintf(L"Warning: could not set file permissions.\n");
    DWORD pid = FindPid(L"Minecraft.Windows.exe");
    if (!pid) { wprintf(L"Minecraft is not running. Open the game first, wait for the main menu, then run this again.\n"); system("pause"); return 1; }
    HANDLE p = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!p) { wprintf(L"Could not open the game process (error %lu).\n", GetLastError()); system("pause"); return 1; }
    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(p, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    WriteProcessMemory(p, mem, dll.c_str(), bytes, nullptr);
    HANDLE t = CreateRemoteThread(p, nullptr, 0,
        (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"), mem, 0, nullptr);
    if (!t) { wprintf(L"Injection failed (error %lu).\n", GetLastError()); system("pause"); return 1; }
    WaitForSingleObject(t, 10000);
    DWORD rc = 0; GetExitCodeThread(t, &rc);
    wprintf(rc ? L"Done. The HUD should appear top-left in game.\n" : L"The game refused the DLL (load failed).\n");
    CloseHandle(t); CloseHandle(p);
    system("pause");
    return rc ? 0 : 1;
}
