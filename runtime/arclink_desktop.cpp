// ArcLink desktop streamer: primary screen -> GPU (DXGI desktop duplication) -> Arc hardware H.264 -> ArcLink server.
// Same low-latency path as games use (direct_stream.inc), plus all-PC sound. Started/stopped by the ArcLink server.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <string>
#include <windows.h>
#include <unknwn.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <timeapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <strmif.h>
#include <initguid.h>
#include <codecapi.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <thread>
#include <vector>

static int portShift() { const char* e = getenv("ARCLINK_PORT_SHIFT"); return e ? atoi(e) : 0; }
static FILE* g_log = nullptr;
static void LOG(const char* fmt, ...) {
    if (!g_log) { char p[MAX_PATH]; GetTempPathA(MAX_PATH, p); strcat_s(p, "arclink_desktop.log"); g_log = _fsopen(p, "w", 0x40); if (!g_log) return; }
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a); fputc('\n', g_log); fflush(g_log);
}
static int envInt(const char* n, int d) { char b[32]; return GetEnvironmentVariableA(n, b, 32) ? atoi(b) : d; }
static const int HZ = envInt("ARCLINK_DESKTOP_HZ", 60);
static void udpSend(int port, const void* d, int n) {
    static SOCKET s = [] { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); return socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); }();
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((u_short)port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    sendto(s, (const char*)d, n, 0, (sockaddr*)&a, sizeof a);
}
#include <array>
static std::atomic<bool> g_quitRequested{false};
#include "direct_stream.inc"
#include "audio_capture.inc"

static uint8_t g_buttons = 0;
static void injectMouse(uint16_t x, uint16_t y, uint8_t b) {
    INPUT in[3] = {}; int n = 0;
    in[n].type = INPUT_MOUSE; in[n].mi.dx = x; in[n].mi.dy = y; in[n].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE; n++;
    auto edge = [&](uint8_t bit, DWORD down, DWORD up) { if ((b & bit) != (g_buttons & bit)) { in[n].type = INPUT_MOUSE; in[n].mi.dwFlags = (b & bit) ? down : up; n++; } };
    edge(1, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP); edge(2, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP);
    g_buttons = b; SendInput(n, in, sizeof(INPUT));
}
static void injectWheel(int16_t d) { INPUT in{}; in.type = INPUT_MOUSE; in.mi.dwFlags = MOUSEEVENTF_WHEEL; in.mi.mouseData = (DWORD)(int)d; SendInput(1, &in, sizeof in); }

static void injectKey(uint16_t vk, uint8_t mods) {   // one key press from the headset's desktop bar (mods: 1 = Alt, 2 = Ctrl)
    INPUT in[6] = {}; int n = 0;
    auto k = [&](WORD v, bool up) { in[n].type = INPUT_KEYBOARD; in[n].ki.wVk = v; in[n].ki.dwFlags = up ? KEYEVENTF_KEYUP : 0; n++; };
    if (mods & 1) k(VK_MENU, false); if (mods & 2) k(VK_CONTROL, false);
    k(vk, false); k(vk, true);
    if (mods & 2) k(VK_CONTROL, true); if (mods & 1) k(VK_MENU, true);
    SendInput(n, in, sizeof(INPUT));
}

int main(int argc, char** argv) {
    g_onMouse = injectMouse; g_onWheel = injectWheel; g_onKey = injectKey;
    // Only one desktop streamer at a time.
    HANDLE one = CreateMutexW(nullptr, TRUE, L"Local\\ArcLinkDesktopStreamer");
    if (!one || GetLastError() == ERROR_ALREADY_EXISTS) { LOG("another desktop streamer is running - exiting"); return 0; }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    timeBeginPeriod(1);
    // Exit with the server that started us.
    HANDLE parent = argc > 1 ? OpenProcess(SYNCHRONIZE, FALSE, (DWORD)atoi(argv[1])) : nullptr;

    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        LOG("no D3D11 device"); return 1; }
    IDXGIDevice* dd = nullptr; IDXGIAdapter* ad = nullptr; IDXGIOutput* out = nullptr; IDXGIOutput1* out1 = nullptr;
    dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd); dd->GetAdapter(&ad);
    if (FAILED(ad->EnumOutputs(0, &out)) || FAILED(out->QueryInterface(__uuidof(IDXGIOutput1), (void**)&out1))) { LOG("no screen output"); return 1; }
    DXGI_OUTPUT_DESC od; out->GetDesc(&od);
    uint32_t W = (uint32_t)(od.DesktopCoordinates.right - od.DesktopCoordinates.left) & ~1u, H = (uint32_t)(od.DesktopCoordinates.bottom - od.DesktopCoordinates.top) & ~1u;

    Direct* d = startDirect(dev, W, H, false);
    if (!d) return 1;
    if (!(argc > 2 && !strcmp(argv[2], "noaudio"))) { g_audioRun = true; std::thread(audioThread, false).detach(); }   // noaudio: shown during a game, which sends its own sound
    LOG("desktop %ux%u streaming", W, H);

    IDXGIOutputDuplication* dup = nullptr; DWORD lastNew = GetTickCount(); bool haveFrame = false;
    while (true) {
        if (parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0) break;
        if (!dup) { HRESULT dh = out1->DuplicateOutput(dev, &dup); if (FAILED(dh)) { static HRESULT lastDh = 0; if (dh != lastDh) { lastDh = dh; LOG("cannot capture the screen yet (0x%08lx) - retrying", (unsigned long)dh); } dup = nullptr; Sleep(250); continue; } }   // e.g. UAC screen: retry
        DXGI_OUTDUPL_FRAME_INFO fi; IDXGIResource* res = nullptr;
        HRESULT hr = dup->AcquireNextFrame(8, &fi, &res);
        if (hr == DXGI_ERROR_ACCESS_LOST) { dup->Release(); dup = nullptr; continue; }
        static int nTo = 0, nGot = 0, nSyncFail = 0, nNoTex = 0; static DWORD lastDiag = GetTickCount(); static HRESULT lastSync = 0;
        if (!haveFrame && GetTickCount() - lastDiag > 30000) { lastDiag = GetTickCount(); LOG("no picture from Windows yet (is the screen off or asleep?): %d timeouts, %d frames offered, %d not a texture, %d lock failures (0x%08lx)", nTo, nGot, nNoTex, nSyncFail, (unsigned long)lastSync); }
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) { nTo++;
            // Nothing changed on screen: resend the last picture now and then so a newly joined headset gets a keyframe.
            if (haveFrame && GetTickCount() - lastNew > 500 && !d->fresh) { d->fresh = 1; lastNew = GetTickCount(); }
            // Still no first picture (screen not changing): start capture again, which always hands over the whole screen once.
            if (!haveFrame && GetTickCount() - lastNew > 1000) { dup->Release(); dup = nullptr; lastNew = GetTickCount(); }
            continue;
        }
        if (FAILED(hr)) { static HRESULT lastHr = 0; if (hr != lastHr) { lastHr = hr; LOG("screen capture error 0x%08lx", (unsigned long)hr); } Sleep(5); continue; }
        static DWORD lastCopy = 0;
        if ((fi.LastPresentTime.QuadPart || !haveFrame) && GetTickCount() - lastCopy >= (DWORD)(1000 / HZ) - 1) {   // new image, capped at HZ
            lastCopy = GetTickCount();
            ID3D11Texture2D* tex = nullptr; res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex);
            nGot++; if (!tex) nNoTex++;
            HRESULT sh = tex ? d->kmGame->AcquireSync(0, haveFrame ? 0 : 50) : E_FAIL; if (sh != S_OK) { nSyncFail++; lastSync = sh; }
            if (tex && sh == S_OK) {
                D3D11_BOX box{0, 0, 0, W, H, 1}; ctx->CopySubresourceRegion(d->shared, 0, 0, 0, 0, tex, 0, &box);
                d->kmGame->ReleaseSync(1); d->fresh = 1; haveFrame = true; lastNew = GetTickCount();
            }
            if (tex) tex->Release();
        }
        res->Release(); dup->ReleaseFrame();
    }
    g_audioRun = false; stopDirect(d);
    return 0;
}
