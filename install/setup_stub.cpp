// ArcLink-Setup.exe: this small program with a zip of ArcLink glued on the end.
// File layout: [this exe][zip][u64 zip size]["ARCLINK1"]. It unpacks the zip to a temp folder with Windows' own tar.exe,
// runs install\install.ps1 from it (the window you see), then deletes the temp folder.
// Anything on the command line is passed to install.ps1 (used for testing: -Silent -NoAdmin ...).
#include <windows.h>
#include <string>
#include <cstdio>
#include <cstring>

static bool run(std::wstring cmd, bool hidden) {
    STARTUPINFOW si{sizeof si}; PROCESS_INFORMATION pi{};
    if (hidden) { si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE; }
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, hidden ? CREATE_NO_WINDOW : 0, nullptr, nullptr, &si, &pi)) return false;
    // keep our little "getting ready" window alive while waiting
    for (;;) { DWORD r = MsgWaitForMultipleObjects(1, &pi.hProcess, FALSE, INFINITE, QS_ALLINPUT); if (r == WAIT_OBJECT_0) break; MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); }
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); return code == 0;
}
static int fail(const wchar_t* why) { MessageBoxW(nullptr, why, L"ArcLink Setup", MB_ICONERROR); return 1; }

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR args, int) {
    wchar_t self[MAX_PATH * 2], tmp[MAX_PATH], sys[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 2); GetTempPathW(MAX_PATH, tmp); GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring dir = std::wstring(tmp) + L"ArcLinkSetup_" + std::to_wstring(GetTickCount64());
    std::wstring zip = dir + L"\\payload.zip", S = sys;

    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    HWND splash = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"\r\nGetting ArcLink ready...", WS_POPUP | WS_VISIBLE | WS_BORDER | SS_CENTER,
                                  sw / 2 - 170, sh / 2 - 35, 340, 70, nullptr, nullptr, inst, nullptr);
    SendMessageW(splash, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE); UpdateWindow(splash);

    FILE* f = _wfopen(self, L"rb"); if (!f) return fail(L"Setup could not read itself.");
    unsigned char tail[16]; _fseeki64(f, -16, SEEK_END); long long end = _ftelli64(f);
    if (fread(tail, 1, 16, f) != 16 || memcmp(tail + 8, "ARCLINK1", 8)) { fclose(f); return fail(L"This Setup file is incomplete. Please download it again."); }
    unsigned long long n; memcpy(&n, tail, 8);
    if ((long long)n > end) { fclose(f); return fail(L"This Setup file is damaged. Please download it again."); }
    CreateDirectoryW(dir.c_str(), nullptr);
    FILE* o = _wfopen(zip.c_str(), L"wb"); if (!o) { fclose(f); return fail(L"Setup could not write to your temporary folder."); }
    _fseeki64(f, end - (long long)n, SEEK_SET);
    static char buf[1 << 20];
    while (n) { size_t k = fread(buf, 1, n < sizeof buf ? (size_t)n : sizeof buf, f); if (!k || fwrite(buf, 1, k, o) != k) break; n -= k; }
    fclose(o); fclose(f);
    bool ok = !n && run(L"\"" + S + L"\\tar.exe\" -xf \"" + zip + L"\" -C \"" + dir + L"\"", true);
    DeleteFileW(zip.c_str());
    DestroyWindow(splash);
    int rc = 0;
    if (!ok) rc = fail(L"Setup could not unpack its files. Check that you have free disk space, then try again.");
    else run(L"\"" + S + L"\\WindowsPowerShell\\v1.0\\powershell.exe\" -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + dir + L"\\install\\install.ps1\" -Source \"" + dir + L"\" " + args, true);
    run(L"\"" + S + L"\\cmd.exe\" /c rd /s /q \"" + dir + L"\"", true);
    return rc;
}
