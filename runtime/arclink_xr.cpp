// ArcLink XR â€” a minimal OpenXR 1.x runtime for Windows / Direct3D 11.
//
// How it works:
//   * Games load this DLL through the OpenXR loader (it is registered as the active runtime).
//   * Head + controller tracking arrives from the ArcLink server as UDP packets on 127.0.0.1:9944
//     (the headset/phone browser sends them over WebRTC -> PC dashboard -> server -> here).
//   * Each submitted frame's two eye images are drawn side-by-side into the "ArcLink XR Mirror"
//     window. The ArcLink dashboard captures that window, hardware-encodes it and streams it back,
//     where the headset shows it full-FOV per eye ("PC VR" view).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <unknwn.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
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
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include "openxr/openxr.h"
#include "openxr/openxr_platform.h"
#include "openxr/openxr_loader_negotiation.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <share.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

// ------------------------------------------------------------------ utils
static int portShift() { const char* e = getenv("ARCLINK_PORT_SHIFT"); return e ? atoi(e) : 0; }   // tests run beside the real ArcLink
static FILE* g_log = nullptr;
static void LOG(const char* fmt, ...) {
    if (!g_log) {
        char p[MAX_PATH]; GetTempPathA(MAX_PATH, p); strcat_s(p, "arclink_xr.log");
        g_log = _fsopen(p, "w", _SH_DENYNO);  // shared: readable while a game runs
        if (!g_log) return;
    }
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a); fputc('\n', g_log); fflush(g_log);
}
static int envInt(const char* n, int d) { char b[32]; return GetEnvironmentVariableA(n, b, 32) ? atoi(b) : d; }

static XrTime nowNs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (XrTime)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}

struct V3 { float x = 0, y = 0, z = 0; };
struct Qt { float x = 0, y = 0, z = 0, w = 1; };
struct Pose { Qt q; V3 p; };
static V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static V3 scale(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
static Qt qmul(Qt a, Qt b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
static Qt conj(Qt q) { return {-q.x, -q.y, -q.z, q.w}; }
static V3 rot(Qt q, V3 v) { V3 u{q.x, q.y, q.z}; V3 t = scale(cross(u, v), 2); return v + scale(t, q.w) + cross(u, t); }
static Pose mul(const Pose& a, const Pose& b) { return {qmul(a.q, b.q), a.p + rot(a.q, b.p)}; }
static Pose inv(const Pose& a) { Qt qi = conj(a.q); return {qi, scale(rot(qi, a.p), -1)}; }
static Pose fromXr(const XrPosef& p) { return {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, {p.position.x, p.position.y, p.position.z}}; }
static XrPosef toXr(const Pose& p) { XrPosef o; o.orientation = {p.q.x, p.q.y, p.q.z, p.q.w}; o.position = {p.p.x, p.p.y, p.p.z}; return o; }
static Qt norm(Qt q) { float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w); if (l < 1e-6f) return {}; return {q.x / l, q.y / l, q.z / l, q.w / l}; }

// ------------------------------------------------------------------ tracking (UDP from ArcLink server)
struct Hand { Pose pose; float trig = 0, grip = 0, sx = 0, sy = 0, a = 0, b = 0, stick = 0, menu = 0; bool valid = false; V3 vel, avel; };
struct Track { Pose head; float fov[4] = {-1.0f, 1.0f, 1.0f, -1.0f}; float ipd = 0.063f; Hand hand[2]; XrTime stamp = 0; };
static std::mutex g_tmx;
static Track g_track;
static std::once_flag g_udpOnce;

static void udpThread() {
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);   // programs the game starts must not keep the tracking port after it closes
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((u_short)(9944 + portShift())); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    for (int tries = 0; bind(s, (sockaddr*)&a, sizeof a) != 0; tries++) {   // port still held by a closing game: keep trying instead of giving up
        if (tries == 0) LOG("tracking port busy (%d), waiting for it", WSAGetLastError());
        Sleep(500);
    }
    LOG("tracking: listening on udp 9944");
    float f[44];
    for (;;) {
        int n = recv(s, (char*)f, sizeof f, 0);
        if (n != sizeof f) continue;
        Track t; int i = 0;
        auto p3 = [&](V3& v) { v = {f[i], f[i + 1], f[i + 2]}; i += 3; };
        auto q4 = [&](Qt& q) { q = norm({f[i], f[i + 1], f[i + 2], f[i + 3]}); i += 4; };
        p3(t.head.p); q4(t.head.q);
        for (int k = 0; k < 4; k++) t.fov[k] = f[i++];
        t.ipd = f[i++];
        for (int h = 0; h < 2; h++) {
            Hand& H = t.hand[h]; p3(H.pose.p); q4(H.pose.q);
            H.trig = f[i++]; H.grip = f[i++]; H.sx = f[i++]; H.sy = f[i++]; H.a = f[i++]; H.b = f[i++]; H.stick = f[i++]; H.menu = f[i++];
            H.valid = f[i++] > 0.5f;
        }
        t.stamp = nowNs();
        // Hand velocity, measured over about 50 ms so Wi-Fi bunching does not turn into spikes.
        static Track past[16]; static int np = 0;
        for (int back = 1; back <= 15 && back <= np; back++) {
            const Track& o = past[(np - back) % 16]; float dt = (float)(t.stamp - o.stamp) * 1e-9f;
            if (dt < 0.045f && back < 15 && back < np) continue;
            if (dt > 0.005f && dt < 0.3f) for (int h = 0; h < 2; h++) {
                if (!t.hand[h].valid || !o.hand[h].valid) continue;
                t.hand[h].vel = scale(t.hand[h].pose.p + scale(o.hand[h].pose.p, -1), 1 / dt);
                Qt d = qmul(t.hand[h].pose.q, conj(o.hand[h].pose.q)); float k = (d.w < 0 ? -2.f : 2.f) / dt;
                t.hand[h].avel = {d.x * k, d.y * k, d.z * k};
            }
            break;
        }
        past[np++ % 16] = t;
        std::lock_guard<std::mutex> l(g_tmx); g_track = t;
    }
}
static Track getTrack() {
    std::lock_guard<std::mutex> l(g_tmx);
    Track t = g_track;
    if (t.stamp == 0) t.head.p = {0, 1.6f, 0};  // no device yet: sit the user at standing height
    return t;
}

// ------------------------------------------------------------------ status + game audio to the ArcLink server
static void udpSend(int port, const void* d, int n) {
    static SOCKET s = [] { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); SOCKET k = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); SetHandleInformation((HANDLE)k, HANDLE_FLAG_INHERIT, 0); return k; }();
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((u_short)port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    sendto(s, (const char*)d, n, 0, (sockaddr*)&a, sizeof a);
}
// "XR 1 <app>" = a game is presenting frames, "XR 0" = stopped. The server switches headsets to PC VR view.
static void notifyStatus(bool on, const std::string& app) { std::string m = on ? "XR 1 " + std::to_string(GetCurrentProcessId()) + "|" + app : "XR 0"; udpSend(9945 + portShift(), m.data(), (int)m.size()); }

#include "audio_capture.inc"

// ------------------------------------------------------------------ object model
struct Instance;
struct Session;
struct ActionSet { std::string name; };
struct Bind { int hand; std::string comp; };
struct Action {
    ActionSet* set; XrActionType type; std::string name; std::vector<XrPath> sub;
    std::vector<Bind> binds;
    float cur[3] = {}, prev[3] = {}; XrVector2f cur2[3] = {}; XrTime changed[3] = {};
};
struct Swapchain {
    Session* s; std::vector<ID3D11Texture2D*> img; std::vector<ID3D11ShaderResourceView*> srv;
    uint32_t next = 0, released = 0; bool srgb = false, depth = false; uint32_t w, h, layers;
};
enum SpaceKind { SP_VIEW, SP_LOCAL, SP_STAGE, SP_HAND };
struct Space { Session* s; SpaceKind kind; int hand = 0; Pose offset; Action* late = nullptr; };   // late: hand not known until bindings attach

struct Instance {
    std::vector<std::string> paths{""};
    std::map<std::string, XrPath> pathIds;
    std::map<XrPath, std::vector<XrActionSuggestedBinding>> suggested;
    std::string app;
    XrPath path(const std::string& s) {
        auto it = pathIds.find(s); if (it != pathIds.end()) return it->second;
        paths.push_back(s); return pathIds[s] = (XrPath)(paths.size() - 1);
    }
};
struct Session {
    Instance* inst; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    ID3D11Device1* dev1 = nullptr; ID3D11DeviceContext1* ctx1 = nullptr; ID3DDeviceContextState* myState = nullptr;
    XrSessionState state = XR_SESSION_STATE_IDLE; bool running = false, exitRequested = false;
    std::vector<Action*> actions; XrPath profile = XR_NULL_PATH;
    XrTime nextFrame = 0; int64_t period;
    float localHeight = 1.6f;
    Hand snap[2];
    // mirror
    HWND hwnd = nullptr; IDXGISwapChain1* sc = nullptr; ID3D11RenderTargetView *rtvSrgb = nullptr, *rtvLin = nullptr;
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr; ID3D11Buffer* cb = nullptr; ID3D11SamplerState* samp = nullptr;
    uint32_t mw = 0, mh = 0;
    struct Direct* direct = nullptr;   // hardware-encoded stream to the headset
};

static std::mutex g_evmx;
static std::deque<XrEventDataBuffer> g_events;
static void pushState(Session* s, XrSessionState st) {
    s->state = st;
    XrEventDataBuffer b{XR_TYPE_EVENT_DATA_BUFFER};
    auto* e = (XrEventDataSessionStateChanged*)&b;
    e->type = XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED; e->next = nullptr;
    e->session = (XrSession)s; e->state = st; e->time = nowNs();
    std::lock_guard<std::mutex> l(g_evmx); g_events.push_back(b);
    LOG("session state -> %d", (int)st);
}

// Render size per eye (incl. timewarp margin) comes from %LOCALAPPDATA%\ArcLink\quality.json (written by the ArcLink server),
// so every launch of any game uses the preset you picked. Environment variables still override it.
static int readCfgInt(const char* key, int def) {
    char p[MAX_PATH]; if (!GetEnvironmentVariableA("LOCALAPPDATA", p, MAX_PATH)) return def;
    strcat_s(p, "\\ArcLink\\quality.json"); FILE* f = nullptr; fopen_s(&f, p, "rb"); if (!f) return def;
    char buf[1024] = {}; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
    std::string k = std::string("\"") + key + "\""; const char* q = strstr(buf, k.c_str()); if (!q) return def;
    q = strchr(q, ':'); return q ? atoi(q + 1) : def;
}
static const uint32_t EYE_W = (uint32_t)envInt("ARCLINK_EYE_W", readCfgInt("eyeW", 1024));
static uint32_t EYE_H_DEF() { return (uint32_t)readCfgInt("eyeH", 1104); }
static const uint32_t EYE_H = (uint32_t)envInt("ARCLINK_EYE_H", (int)EYE_H_DEF());
// Render a little wider than the headset shows so head turns during the stream delay never reveal black edges.
static const float OVERSCAN = envInt("ARCLINK_OVERSCAN_PCT", 108) / 100.f;
static std::atomic<bool> g_quitRequested{false};
static const int HZ = envInt("ARCLINK_HZ", readCfgInt("hz", 72) == 90 ? 90 : 72);   // frame rate chosen in the headset

template <class T> static T* H(uint64_t h) { return (T*)(uintptr_t)h; }
#define HV(x) ((uint64_t)(uintptr_t)(x))

// ------------------------------------------------------------------ mirror window
static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) return 0;  // the game owns the lifetime
    if (m == WM_GETMINMAXINFO) { ((MINMAXINFO*)l)->ptMaxTrackSize = {16384, 16384}; return 0; }  // keep full size even if bigger than the screen
    return DefWindowProcW(h, m, w, l);
}
static HWND makeMirrorWindow(uint32_t w, uint32_t h) {
    HWND out = nullptr; std::atomic<bool> ready{false};
    std::thread([&] {
        WNDCLASSW wc{}; wc.lpfnWndProc = wndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"ArcLinkMirror";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        RegisterClassW(&wc);
        // Cover the primary monitor, on top of everything: ArcLink streams the screen while you're in the headset.
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
        RECT r = mi.rcMonitor;
        HWND hw = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"ArcLinkMirror", L"ArcLink XR Mirror", WS_POPUP,
                                  r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        ShowWindow(hw, SW_SHOWNOACTIVATE);
        SetWindowPos(hw, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        out = hw; ready = true;
        MSG msg; while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }).detach();
    while (!ready) Sleep(1);
    return out;
}

static const char* kShader = R"(
Texture2DArray t : register(t0); SamplerState s : register(s0);
cbuffer C : register(b0) { float4 rect; float slice; float toSrgb; float2 pad; };
struct O { float4 pos : SV_Position; float2 uv : TEXCOORD; };
O vs(uint id : SV_VertexID) { O o; float2 uv = float2((id << 1) & 2, id & 2); o.uv = uv; o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
float4 ps(O i) : SV_Target {
    float3 c = t.SampleLevel(s, float3(rect.xy + i.uv * rect.zw, slice), 0).rgb;
    if (toSrgb > 0.5) c = lerp(1.055 * pow(max(c, 1e-6), 1.0 / 2.4) - 0.055, c * 12.92, step(c, 0.0031308));
    return float4(c, 1);
}
)";

// Shaders + our own D3D11 pipeline state (swapped in and out so the game's state is never disturbed).
static bool initPipeline(Session* s) {
    ID3DBlob *v = nullptr, *p = nullptr, *err = nullptr;
    D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "vs", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &v, &err);
    D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "ps", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &p, &err);
    if (!v || !p) { LOG("shader compile failed: %s", err ? (char*)err->GetBufferPointer() : "?"); return false; }
    s->dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &s->vs);
    s->dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &s->ps);
    v->Release(); p->Release();
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 32; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    s->dev->CreateBuffer(&bd, nullptr, &s->cb);
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    s->dev->CreateSamplerState(&sd, &s->samp);
    s->dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&s->dev1);
    s->ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&s->ctx1);
    D3D_FEATURE_LEVEL fl = s->dev->GetFeatureLevel();
    if (s->dev1) s->dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &s->myState);
    return true;
}

// Draw both eyes side by side into a render target. rtvSrgb may be null: then sRGB eye images are re-encoded in the shader.
static void drawSBS(Session* s, const XrCompositionLayerProjection* L, ID3D11RenderTargetView* rtvSrgb, ID3D11RenderTargetView* rtvLin, uint32_t W, uint32_t Hh) {
    if (L->viewCount < 2 || !s->vs) return;
    ID3DDeviceContextState* appState = nullptr;
    if (s->myState && s->ctx1) s->ctx1->SwapDeviceContextState(s->myState, &appState);
    for (uint32_t e = 0; e < 2; e++) {
        const auto& v = L->views[e];
        auto* sw = H<Swapchain>(HV(v.subImage.swapchain));
        if (!sw || sw->srv.empty()) continue;
        bool viaSrgbTarget = sw->srgb && rtvSrgb;
        ID3D11RenderTargetView* rtv = viaSrgbTarget ? rtvSrgb : rtvLin;
        s->ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp{(float)(e * W / 2), 0, (float)(W / 2), (float)Hh, 0, 1};
        s->ctx->RSSetViewports(1, &vp);
        const auto& r = v.subImage.imageRect;
        float c[8] = {(float)r.offset.x / sw->w, (float)r.offset.y / sw->h, (float)r.extent.width / sw->w, (float)r.extent.height / sw->h,
                      (float)v.subImage.imageArrayIndex, (sw->srgb && !viaSrgbTarget) ? 1.f : 0.f, 0, 0};
        s->ctx->UpdateSubresource(s->cb, 0, nullptr, c, 0, 0);
        s->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        s->ctx->VSSetShader(s->vs, nullptr, 0); s->ctx->PSSetShader(s->ps, nullptr, 0);
        s->ctx->PSSetConstantBuffers(0, 1, &s->cb); s->ctx->PSSetSamplers(0, 1, &s->samp);
        ID3D11ShaderResourceView* srv = sw->srv[sw->released]; s->ctx->PSSetShaderResources(0, 1, &srv);
        s->ctx->Draw(3, 0);
    }
    ID3D11ShaderResourceView* none = nullptr; s->ctx->PSSetShaderResources(0, 1, &none);
    if (s->myState && s->ctx1) s->ctx1->SwapDeviceContextState(appState, nullptr);
    if (appState) appState->Release();
}

// Optional desktop mirror window (ARCLINK_MIRROR=1). Off by default: the direct stream doesn't need it, and it costs GPU.
static bool initMirror(Session* s) {
    DPI_AWARENESS_CONTEXT old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    SetThreadDpiAwarenessContext(old);
    uint32_t w = (uint32_t)(mi.rcMonitor.right - mi.rcMonitor.left), h = (uint32_t)(mi.rcMonitor.bottom - mi.rcMonitor.top);
    if (w < 640 || h < 480) { w = 2560; h = 1440; }
    s->mw = w; s->mh = h;
    s->hwnd = makeMirrorWindow(w, h);
    IDXGIDevice* dd = nullptr; IDXGIAdapter* ad = nullptr; IDXGIFactory2* f = nullptr;
    s->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd); dd->GetAdapter(&ad); ad->GetParent(__uuidof(IDXGIFactory2), (void**)&f);
    DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = w; d.Height = h; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = f->CreateSwapChainForHwnd(s->dev, s->hwnd, &d, nullptr, nullptr, &s->sc);
    f->MakeWindowAssociation(s->hwnd, DXGI_MWA_NO_ALT_ENTER);
    f->Release(); ad->Release(); dd->Release();
    if (FAILED(hr)) { LOG("mirror swapchain failed %08x", hr); return false; }
    ID3D11Texture2D* bb; s->sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
    D3D11_RENDER_TARGET_VIEW_DESC rd{}; rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; s->dev->CreateRenderTargetView(bb, &rd, &s->rtvSrgb);
    rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; s->dev->CreateRenderTargetView(bb, &rd, &s->rtvLin);
    bb->Release();
    LOG("mirror %ux%u ready", w, h);
    return true;
}

#include "direct_stream.inc"

static Pose world(Space* sp, const Track& t, bool* valid);
static void snapshotFrame(Session* s, const XrCompositionLayerProjection* L) {
    const uint32_t W = (EYE_W * 2 + 15) & ~15u, Hh = (EYE_H + 15) & ~15u;   // exactly what the encoder gets
    D3D11_TEXTURE2D_DESC td{W, Hh, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET};
    ID3D11Texture2D* rt = nullptr; ID3D11RenderTargetView* rtv = nullptr; ID3D11Texture2D* st = nullptr;
    if (FAILED(s->dev->CreateTexture2D(&td, nullptr, &rt))) return;
    s->dev->CreateRenderTargetView(rt, nullptr, &rtv);
    drawSBS(s, L, nullptr, rtv, W, Hh);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    s->dev->CreateTexture2D(&td, nullptr, &st); s->ctx->CopyResource(st, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(s->ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        char p[MAX_PATH]; GetTempPathA(MAX_PATH, p); strcat_s(p, "arclink_mirror.bmp");
        FILE* f = nullptr; fopen_s(&f, p, "wb");
        if (f) { BITMAPFILEHEADER fh{0x4D42, 0, 0, 0, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
            BITMAPINFOHEADER ih{sizeof(BITMAPINFOHEADER), (LONG)W, -(LONG)Hh, 1, 32, BI_RGB}; fh.bfSize = fh.bfOffBits + W * Hh * 4;
            fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f);
            for (uint32_t y = 0; y < Hh; y++) fwrite((uint8_t*)m.pData + y * m.RowPitch, 4, W, f);
            fclose(f); }
        s->ctx->Unmap(st, 0);
    }
    st->Release(); rtv->Release(); rt->Release();
}
// Called once per submitted frame from xrEndFrame (game's render thread).
static void submitFrame(Session* s, const XrCompositionLayerProjection* L) {
    static int logged = 0;
    if (logged++ < 1) for (uint32_t e = 0; e < L->viewCount; e++) {
        auto* sw = H<Swapchain>(HV(L->views[e].subImage.swapchain)); const auto& r = L->views[e].subImage.imageRect;
        LOG("frame: eye %u %ux%u layers %u rect %dx%d slice %u", e, sw ? sw->w : 0, sw ? sw->h : 0, sw ? sw->layers : 0,
            r.extent.width, r.extent.height, L->views[e].subImage.imageArrayIndex);
    }
    // Direct stream: never wait - if the encoder still holds the shared frame, skip this one.
    if (s->direct && g_restartEnc.exchange(false)) { LOG("restarting encoder with new settings"); stopDirect(s->direct); }
    if (!s->direct && !getenv("ARCLINK_NO_DIRECT")) s->direct = startDirect(s->dev, (EYE_W * 2 + 15) & ~15u, (EYE_H + 15) & ~15u, true);
    if (s->direct) {
        Direct* d = s->direct; d->submitted++;
        if (d->kmGame->AcquireSync(0, 0) == S_OK) {
            drawSBS(s, L, nullptr, d->rtv, d->W, d->H);
            Track t = getTrack(); bool ok;
            Pose base = world(H<Space>(HV(L->space)), t, &ok);
            Pose e0 = mul(base, fromXr(L->views[0].pose)), e1 = mul(base, fromXr(L->views[1].pose));
            float* m = d->meta;
            m[0] = e0.q.x; m[1] = e0.q.y; m[2] = e0.q.z; m[3] = e0.q.w;
            m[4] = (e0.p.x + e1.p.x) / 2; m[5] = (e0.p.y + e1.p.y) / 2; m[6] = (e0.p.z + e1.p.z) / 2;
            for (int e = 0; e < 2; e++) { const XrFovf& f = L->views[e].fov;
                m[7 + e * 4] = tanf(f.angleLeft); m[8 + e * 4] = tanf(f.angleRight); m[9 + e * 4] = tanf(f.angleUp); m[10 + e * 4] = tanf(f.angleDown); }
            d->kmGame->ReleaseSync(1); d->fresh = 1;
        } else d->skipped++;
    }
    if (s->sc) { drawSBS(s, L, s->rtvSrgb, s->rtvLin, s->mw, s->mh); s->sc->Present(0, 0); }
    static int snapCheck = 0;
    if (++snapCheck % 30 == 0) {   // test tooling: snapshot what the game draws, on request
        char p[MAX_PATH]; GetTempPathA(MAX_PATH, p); strcat_s(p, "arclink_snap.req");
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) { DeleteFileA(p); snapshotFrame(s, L); }
    }
}

// ------------------------------------------------------------------ helpers
template <class T> static XrResult fill(uint32_t cap, uint32_t* cnt, T* out, const std::vector<T>& v) {
    if (!cnt) return XR_ERROR_VALIDATION_FAILURE;
    *cnt = (uint32_t)v.size();
    if (cap == 0) return XR_SUCCESS;
    if (cap < v.size()) return XR_ERROR_SIZE_INSUFFICIENT;
    for (size_t i = 0; i < v.size(); i++) out[i] = v[i];
    return XR_SUCCESS;
}
static XrResult fillStr(uint32_t cap, uint32_t* cnt, char* buf, const std::string& s) {
    *cnt = (uint32_t)s.size() + 1;
    if (cap == 0) return XR_SUCCESS;
    if (cap < *cnt) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(buf, s.c_str(), *cnt); return XR_SUCCESS;
}
static const char* kExts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME, XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME,
                              XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME};

// ------------------------------------------------------------------ instance
static XrResult XRAPI_CALL rtEnumerateInstanceExtensionProperties(const char* layer, uint32_t cap, uint32_t* cnt, XrExtensionProperties* p) {
    if (layer) return XR_ERROR_API_LAYER_NOT_PRESENT;
    uint32_t n = (uint32_t)(sizeof kExts / sizeof *kExts); *cnt = n;
    if (cap == 0) return XR_SUCCESS;
    if (cap < n) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < n; i++) { strcpy_s(p[i].extensionName, kExts[i]); p[i].extensionVersion = 1; }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtEnumerateApiLayerProperties(uint32_t, uint32_t* cnt, XrApiLayerProperties*) { *cnt = 0; return XR_SUCCESS; }

static XrResult XRAPI_CALL rtCreateInstance(const XrInstanceCreateInfo* ci, XrInstance* out) {
    if (XR_VERSION_MAJOR(ci->applicationInfo.apiVersion) != 1 || XR_VERSION_MINOR(ci->applicationInfo.apiVersion) > 1) return XR_ERROR_API_VERSION_UNSUPPORTED;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        bool ok = false; for (auto e : kExts) ok |= !strcmp(e, ci->enabledExtensionNames[i]);
        if (!ok) { LOG("app asked for unsupported extension %s", ci->enabledExtensionNames[i]); return XR_ERROR_EXTENSION_NOT_PRESENT; }
    }
    auto* in = new Instance; in->app = ci->applicationInfo.applicationName;
    LOG("xrCreateInstance: app '%s' engine '%s'", ci->applicationInfo.applicationName, ci->applicationInfo.engineName);
    g_qvs = readCfgInt("qvs", 50); g_lowPower = readCfgInt("lowPower", 1); g_scalePct = readCfgInt("scale", 100); g_wantBitrate = (uint32_t)readCfgInt("bitrate", 30000000);
    std::call_once(g_udpOnce, [] { std::thread(udpThread).detach(); });
    *out = (XrInstance)in; return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtDestroyInstance(XrInstance i) { delete H<Instance>(HV(i)); return XR_SUCCESS; }
static XrResult XRAPI_CALL rtGetInstanceProperties(XrInstance, XrInstanceProperties* p) {
    p->runtimeVersion = XR_MAKE_VERSION(0, 2, 0); strcpy_s(p->runtimeName, "ArcLink XR"); return XR_SUCCESS;
}
static std::vector<Session*> g_sessions;
static XrResult XRAPI_CALL rtPollEvent(XrInstance, XrEventDataBuffer* b) {
    if (g_quitRequested.exchange(false)) for (auto* s : g_sessions) if (s->running && !s->exitRequested) {
        LOG("quit requested from headset"); s->exitRequested = true;
        pushState(s, XR_SESSION_STATE_VISIBLE); pushState(s, XR_SESSION_STATE_SYNCHRONIZED); pushState(s, XR_SESSION_STATE_STOPPING); }
    std::lock_guard<std::mutex> l(g_evmx);
    if (g_events.empty()) return XR_EVENT_UNAVAILABLE;
    *b = g_events.front(); g_events.pop_front(); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtResultToString(XrInstance, XrResult r, char out[XR_MAX_RESULT_STRING_SIZE]) {
    sprintf_s(out, XR_MAX_RESULT_STRING_SIZE, r == XR_SUCCESS ? "XR_SUCCESS" : "XR_RESULT_%d", (int)r); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtStructureTypeToString(XrInstance, XrStructureType t, char out[XR_MAX_STRUCTURE_NAME_SIZE]) {
    sprintf_s(out, XR_MAX_STRUCTURE_NAME_SIZE, "XR_STRUCTURE_TYPE_%d", (int)t); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtStringToPath(XrInstance i, const char* s, XrPath* p) { *p = H<Instance>(HV(i))->path(s); return XR_SUCCESS; }
static XrResult XRAPI_CALL rtPathToString(XrInstance i, XrPath p, uint32_t cap, uint32_t* cnt, char* buf) {
    auto* in = H<Instance>(HV(i)); if (p == 0 || p >= in->paths.size()) return XR_ERROR_PATH_INVALID;
    return fillStr(cap, cnt, buf, in->paths[p]);
}

// ------------------------------------------------------------------ system
static XrResult XRAPI_CALL rtGetSystem(XrInstance, const XrSystemGetInfo* gi, XrSystemId* id) {
    if (gi->formFactor != XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY) return XR_ERROR_FORM_FACTOR_UNSUPPORTED;
    *id = 1; return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtGetSystemProperties(XrInstance, XrSystemId, XrSystemProperties* p) {
    p->systemId = 1; p->vendorId = 0xA2C1; strcpy_s(p->systemName, "ArcLink XR (wireless browser headset)");
    p->graphicsProperties.maxSwapchainImageWidth = 4096; p->graphicsProperties.maxSwapchainImageHeight = 4096; p->graphicsProperties.maxLayerCount = 16;
    p->trackingProperties.orientationTracking = XR_TRUE; p->trackingProperties.positionTracking = XR_TRUE;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtEnumerateViewConfigurations(XrInstance, XrSystemId, uint32_t cap, uint32_t* cnt, XrViewConfigurationType* t) {
    return fill(cap, cnt, t, std::vector<XrViewConfigurationType>{XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO});
}
static XrResult XRAPI_CALL rtGetViewConfigurationProperties(XrInstance, XrSystemId, XrViewConfigurationType t, XrViewConfigurationProperties* p) {
    if (t != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    p->viewConfigurationType = t; p->fovMutable = XR_FALSE; return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtEnumerateViewConfigurationViews(XrInstance, XrSystemId, XrViewConfigurationType t, uint32_t cap, uint32_t* cnt, XrViewConfigurationView* v) {
    if (t != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VIEW_CONFIGURATION_TYPE_UNSUPPORTED;
    *cnt = 2; if (cap == 0) return XR_SUCCESS; if (cap < 2) return XR_ERROR_SIZE_INSUFFICIENT;
    for (int i = 0; i < 2; i++) {
        v[i].recommendedImageRectWidth = EYE_W; v[i].recommendedImageRectHeight = EYE_H;
        v[i].maxImageRectWidth = 4096; v[i].maxImageRectHeight = 4096;
        v[i].recommendedSwapchainSampleCount = 1; v[i].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtEnumerateEnvironmentBlendModes(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t cap, uint32_t* cnt, XrEnvironmentBlendMode* m) {
    return fill(cap, cnt, m, std::vector<XrEnvironmentBlendMode>{XR_ENVIRONMENT_BLEND_MODE_OPAQUE});
}
static XrResult XRAPI_CALL rtGetD3D11GraphicsRequirementsKHR(XrInstance, XrSystemId, XrGraphicsRequirementsD3D11KHR* r) {
    IDXGIFactory1* f; CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f);
    IDXGIAdapter1* a; f->EnumAdapters1(0, &a); DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d);
    r->adapterLuid = d.AdapterLuid; r->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    a->Release(); f->Release(); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtConvertWin32PerformanceCounterToTimeKHR(XrInstance, const LARGE_INTEGER* c, XrTime* t) {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); *t = (XrTime)((double)c->QuadPart * 1e9 / (double)f.QuadPart); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtConvertTimeToWin32PerformanceCounterKHR(XrInstance, XrTime t, LARGE_INTEGER* c) {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); c->QuadPart = (LONGLONG)((double)t * (double)f.QuadPart / 1e9); return XR_SUCCESS;
}

// ------------------------------------------------------------------ session
static XrResult XRAPI_CALL rtCreateSession(XrInstance i, const XrSessionCreateInfo* ci, XrSession* out) {
    const XrGraphicsBindingD3D11KHR* gb = nullptr;
    for (auto* n = (const XrBaseInStructure*)ci->next; n; n = n->next)
        if (n->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) gb = (const XrGraphicsBindingD3D11KHR*)n;
    if (!gb || !gb->device) { LOG("xrCreateSession: no D3D11 binding (only D3D11 games are supported)"); return XR_ERROR_GRAPHICS_DEVICE_INVALID; }
    auto* s = new Session; s->inst = H<Instance>(HV(i)); s->dev = gb->device; s->dev->AddRef(); s->dev->GetImmediateContext(&s->ctx);
    s->period = 1000000000LL / HZ;
    // On an integrated GPU the game, screen capture and video encoder share one GPU. Give the game slightly lower
    // priority so capture + encode always get their turn (smooth stream beats extra game frames nobody sees).
    { IDXGIDevice* dd = nullptr; if (SUCCEEDED(s->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd))) {
        HRESULT hr = dd->SetGPUThreadPriority(envInt("ARCLINK_GAME_GPU_PRIORITY", -3)); LOG("game GPU priority set (%08x)", (unsigned)hr); dd->Release(); } }
    initPipeline(s);
    if (envInt("ARCLINK_MIRROR", 0)) initMirror(s);
    *out = (XrSession)s;
    g_sessions.push_back(s);
    pushState(s, XR_SESSION_STATE_IDLE); pushState(s, XR_SESSION_STATE_READY);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtDestroySession(XrSession h) {
    auto* s = H<Session>(HV(h));
    if (s->running) { notifyStatus(false, ""); g_audioRun = false; }
    stopDirect(s->direct);
    if (s->hwnd) PostMessageW(s->hwnd, WM_QUIT, 0, 0), DestroyWindow(s->hwnd);
    for (auto* p : {(IUnknown*)s->sc, (IUnknown*)s->rtvSrgb, (IUnknown*)s->rtvLin, (IUnknown*)s->vs, (IUnknown*)s->ps, (IUnknown*)s->cb,
                    (IUnknown*)s->samp, (IUnknown*)s->myState, (IUnknown*)s->ctx1, (IUnknown*)s->dev1, (IUnknown*)s->ctx, (IUnknown*)s->dev})
        if (p) p->Release();
    g_sessions.erase(std::remove(g_sessions.begin(), g_sessions.end(), s), g_sessions.end());
    delete s; return XR_SUCCESS;
}
// Unity games ignore UI clicks while their window isn't focused, and in VR nobody is looking at the PC screen.
// When a session starts, bring this game's own window to the front (Alt-key trick lets a background process do it).
static void focusGameWindow() {
    struct F { static BOOL CALLBACK cb(HWND h, LPARAM l) {
        DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
        wchar_t cls[64] = {}; GetClassNameW(h, cls, 64);
        if (pid == GetCurrentProcessId() && IsWindowVisible(h) && !GetWindow(h, GW_OWNER) && wcscmp(cls, L"ArcLinkMirror") != 0) { *(HWND*)l = h; return FALSE; }
        return TRUE; } };
    HWND game = nullptr; EnumWindows(F::cb, (LPARAM)&game);
    if (!game || GetForegroundWindow() == game) return;
    keybd_event(VK_MENU, 0, 0, 0); keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
    if (IsIconic(game)) ShowWindow(game, SW_RESTORE);
    SetForegroundWindow(game);
    LOG("focused the game window: %s", GetForegroundWindow() == game ? "yes" : "no");
}

static XrResult XRAPI_CALL rtBeginSession(XrSession h, const XrSessionBeginInfo*) {
    auto* s = H<Session>(HV(h)); if (s->running) return XR_ERROR_SESSION_RUNNING;
    s->running = true;
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS); LOG("VR mode: game process priority set to High");
    Track t = getTrack(); s->localHeight = t.head.p.y > 0.3f ? t.head.p.y : 1.6f;
    pushState(s, XR_SESSION_STATE_SYNCHRONIZED); pushState(s, XR_SESSION_STATE_VISIBLE); pushState(s, XR_SESSION_STATE_FOCUSED);
    notifyStatus(true, s->inst->app);
    std::thread([] { Sleep(1500); focusGameWindow(); Sleep(5000); focusGameWindow(); }).detach();
    if (!g_audioRun.exchange(true)) std::thread(audioThread, true).detach();
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtEndSession(XrSession h) {
    auto* s = H<Session>(HV(h)); if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    s->running = false; pushState(s, XR_SESSION_STATE_IDLE);
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    notifyStatus(false, ""); g_audioRun = false;
    stopDirect(s->direct);
    if (s->exitRequested) pushState(s, XR_SESSION_STATE_EXITING);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtRequestExitSession(XrSession h) {
    auto* s = H<Session>(HV(h)); if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    s->exitRequested = true; pushState(s, XR_SESSION_STATE_VISIBLE); pushState(s, XR_SESSION_STATE_SYNCHRONIZED); pushState(s, XR_SESSION_STATE_STOPPING);
    return XR_SUCCESS;
}

// ------------------------------------------------------------------ swapchains
static const int64_t kFormats[] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
                                   DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D24_UNORM_S8_UINT,
                                   DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
static XrResult XRAPI_CALL rtEnumerateSwapchainFormats(XrSession, uint32_t cap, uint32_t* cnt, int64_t* f) {
    return fill(cap, cnt, f, std::vector<int64_t>(std::begin(kFormats), std::end(kFormats)));
}
// Typeless storage lets the game create views in the format it asked for, and lets us sample it.
static DXGI_FORMAT typeless(DXGI_FORMAT f, DXGI_FORMAT* srv) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: *srv = f; return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_UNORM: *srv = f; return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: *srv = f; return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM: *srv = f; return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: *srv = f; return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM: *srv = f; return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT: *srv = DXGI_FORMAT_R32_FLOAT; return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: *srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM: *srv = DXGI_FORMAT_R16_UNORM; return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: *srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; return DXGI_FORMAT_R32G8X24_TYPELESS;
    default: *srv = f; return f;
    }
}
static XrResult XRAPI_CALL rtCreateSwapchain(XrSession h, const XrSwapchainCreateInfo* ci, XrSwapchain* out) {
    auto* s = H<Session>(HV(h));
    DXGI_FORMAT want = (DXGI_FORMAT)ci->format, srvF;
    bool ok = false; for (auto f : kFormats) ok |= f == ci->format;
    if (!ok) return XR_ERROR_SWAPCHAIN_FORMAT_UNSUPPORTED;
    auto* sw = new Swapchain; sw->s = s; sw->w = ci->width; sw->h = ci->height; sw->layers = std::max(1u, ci->arraySize);
    sw->depth = want == DXGI_FORMAT_D32_FLOAT || want == DXGI_FORMAT_D24_UNORM_S8_UINT || want == DXGI_FORMAT_D16_UNORM || want == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    sw->srgb = want == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || want == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    D3D11_TEXTURE2D_DESC d{}; d.Width = ci->width; d.Height = ci->height; d.MipLevels = std::max(1u, ci->mipCount); d.ArraySize = sw->layers;
    d.Format = typeless(want, &srvF); d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (sw->depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET);
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) d.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    for (int i = 0; i < 3; i++) {
        ID3D11Texture2D* t = nullptr; HRESULT hr = s->dev->CreateTexture2D(&d, nullptr, &t);
        if (FAILED(hr)) { LOG("CreateTexture2D failed %08x fmt %d", hr, (int)want); delete sw; return XR_ERROR_RUNTIME_FAILURE; }
        sw->img.push_back(t);
        if (!sw->depth) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; sd.Format = srvF; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            sd.Texture2DArray.MipLevels = 1; sd.Texture2DArray.ArraySize = sw->layers;
            ID3D11ShaderResourceView* v = nullptr; s->dev->CreateShaderResourceView(t, &sd, &v); sw->srv.push_back(v);
        }
    }
    LOG("swapchain %ux%u x%u fmt %d", ci->width, ci->height, sw->layers, (int)want);
    *out = (XrSwapchain)sw; return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtDestroySwapchain(XrSwapchain h) {
    auto* sw = H<Swapchain>(HV(h));
    for (auto* t : sw->img) t->Release(); for (auto* v : sw->srv) if (v) v->Release();
    delete sw; return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtEnumerateSwapchainImages(XrSwapchain h, uint32_t cap, uint32_t* cnt, XrSwapchainImageBaseHeader* b) {
    auto* sw = H<Swapchain>(HV(h)); *cnt = (uint32_t)sw->img.size();
    if (cap == 0) return XR_SUCCESS; if (cap < sw->img.size()) return XR_ERROR_SIZE_INSUFFICIENT;
    auto* o = (XrSwapchainImageD3D11KHR*)b;
    for (size_t i = 0; i < sw->img.size(); i++) o[i].texture = sw->img[i];
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtAcquireSwapchainImage(XrSwapchain h, const XrSwapchainImageAcquireInfo*, uint32_t* idx) {
    auto* sw = H<Swapchain>(HV(h)); *idx = sw->next; sw->next = (sw->next + 1) % sw->img.size(); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtWaitSwapchainImage(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
static XrResult XRAPI_CALL rtReleaseSwapchainImage(XrSwapchain h, const XrSwapchainImageReleaseInfo*) {
    auto* sw = H<Swapchain>(HV(h)); sw->released = (sw->next + (uint32_t)sw->img.size() - 1) % sw->img.size(); return XR_SUCCESS;
}

// ------------------------------------------------------------------ frames
static XrResult XRAPI_CALL rtWaitFrame(XrSession h, const XrFrameWaitInfo*, XrFrameState* fs) {
    auto* s = H<Session>(HV(h)); if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    static int wf = 0; if (wf++ < 3) LOG("xrWaitFrame #%d", wf);
    XrTime now = nowNs();
    // A late frame never triggers a burst of catch-up frames: that shows as a judder. Restart the schedule from now instead.
    if (s->nextFrame == 0 || now - s->nextFrame > s->period) s->nextFrame = now;
    // Pace the game to the stream rate; sleeping (not spinning) frees the CPU/GPU on a laptop.
    static HANDLE hr = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
    while (now < s->nextFrame) {
        int64_t left = s->nextFrame - now;
        if (hr && left > 1500000) {   // high-resolution timer wakes within ~0.5 ms; Sleep() can overshoot by a whole tick
            LARGE_INTEGER due; due.QuadPart = -((left - 1000000) / 100);
            if (SetWaitableTimer(hr, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(hr, 50);
        } else if (left > 2000000) Sleep((DWORD)(left / 1000000 - 1)); else std::this_thread::yield();
        now = nowNs();
    }
    s->nextFrame += s->period;
    fs->predictedDisplayTime = now + s->period; fs->predictedDisplayPeriod = s->period;
    fs->shouldRender = s->state == XR_SESSION_STATE_VISIBLE || s->state == XR_SESSION_STATE_FOCUSED;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtBeginFrame(XrSession h, const XrFrameBeginInfo*) {
    static int bf = 0; if (bf++ < 3) LOG("xrBeginFrame #%d", bf);
    return H<Session>(HV(h))->running ? XR_SUCCESS : XR_ERROR_SESSION_NOT_RUNNING;
}
static XrResult XRAPI_CALL rtEndFrame(XrSession h, const XrFrameEndInfo* fi) {
    auto* s = H<Session>(HV(h)); if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    static int ef = 0;
    if (ef++ < 5) { LOG("xrEndFrame #%d layers %u blend %d", ef, fi->layerCount, (int)fi->environmentBlendMode);
        for (uint32_t i = 0; i < fi->layerCount; i++) if (fi->layers[i]) LOG("  layer %u type %d", i, (int)fi->layers[i]->type); }
    static XrTime lastBeat = 0; static int framesSince = 0; framesSince++;
    if (nowNs() - lastBeat > 1000000000LL) {   // heartbeat once a second: tells the server we're alive and how fast the game runs
        double secs = (nowNs() - lastBeat) / 1e9; int fps = lastBeat ? (int)(framesSince / secs + 0.5) : 0;
        lastBeat = nowNs(); framesSince = 0;
        static int logN = 0; if (fps && logN++ % 5 == 0) LOG("game fps %d", fps);
        notifyStatus(true, s->inst->app);
    }
    for (uint32_t i = 0; i < fi->layerCount; i++)
        if (fi->layers[i] && fi->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) { submitFrame(s, (const XrCompositionLayerProjection*)fi->layers[i]); break; }
    return XR_SUCCESS;
}

// ------------------------------------------------------------------ spaces
static Pose basePose(Space* sp, const Track& t, bool* valid) {
    *valid = true;
    switch (sp->kind) {
    case SP_STAGE: return {};
    case SP_LOCAL: return {{}, {0, sp->s->localHeight, 0}};
    case SP_VIEW: return t.head;
    default: { int h = sp->late && !sp->late->binds.empty() ? sp->late->binds[0].hand : sp->hand;
        *valid = t.hand[h].valid; return t.hand[h].pose; }
    }
}
static Pose world(Space* sp, const Track& t, bool* valid) { return mul(basePose(sp, t, valid), sp->offset); }

static XrResult XRAPI_CALL rtEnumerateReferenceSpaces(XrSession, uint32_t cap, uint32_t* cnt, XrReferenceSpaceType* t) {
    return fill(cap, cnt, t, std::vector<XrReferenceSpaceType>{XR_REFERENCE_SPACE_TYPE_VIEW, XR_REFERENCE_SPACE_TYPE_LOCAL, XR_REFERENCE_SPACE_TYPE_STAGE});
}
static XrResult XRAPI_CALL rtCreateReferenceSpace(XrSession h, const XrReferenceSpaceCreateInfo* ci, XrSpace* out) {
    SpaceKind k;
    switch (ci->referenceSpaceType) {
    case XR_REFERENCE_SPACE_TYPE_VIEW: k = SP_VIEW; break;
    case XR_REFERENCE_SPACE_TYPE_LOCAL: k = SP_LOCAL; break;
    case XR_REFERENCE_SPACE_TYPE_STAGE: k = SP_STAGE; break;
    default: return XR_ERROR_REFERENCE_SPACE_UNSUPPORTED;
    }
    auto* sp = new Space{H<Session>(HV(h)), k, 0, fromXr(ci->poseInReferenceSpace)};
    *out = (XrSpace)sp; return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtGetReferenceSpaceBoundsRect(XrSession, XrReferenceSpaceType, XrExtent2Df* b) { b->width = 2; b->height = 2; return XR_SUCCESS; }
static XrResult XRAPI_CALL rtCreateActionSpace(XrSession h, const XrActionSpaceCreateInfo* ci, XrSpace* out) {
    auto* s = H<Session>(HV(h)); auto* a = H<Action>(HV(ci->action));
    int hand = 0; std::string sub = ci->subactionPath ? s->inst->paths[ci->subactionPath] : "";
    if (sub.find("right") != std::string::npos) hand = 1;
    else if (sub.empty() && !a->binds.empty()) hand = a->binds[0].hand;
    else if (sub.empty()) for (auto p : a->sub) if (s->inst->paths[p].find("right") != std::string::npos && a->sub.size() == 1) hand = 1;
    // OpenComposite (SteamVR games such as Gorilla Tag) makes one pose action per hand with no subaction path, and creates
    // its spaces before attaching, so the hand is only known later. Guessing here put the right hand on the left one.
    auto* sp = new Space{s, SP_HAND, hand, fromXr(ci->poseInActionSpace), sub.empty() ? a : nullptr};
    *out = (XrSpace)sp; return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtDestroySpace(XrSpace h) { delete H<Space>(HV(h)); return XR_SUCCESS; }
static void locate(Space* sp, Space* base, XrSpaceLocation* loc) {
    Track t = getTrack(); bool v1, v2;
    Pose p = mul(inv(world(base, t, &v2)), world(sp, t, &v1));
    loc->pose = toXr(p);
    loc->locationFlags = (v1 && v2) ? (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                      XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT) : 0;
    for (auto* n = (XrBaseOutStructure*)loc->next; n; n = n->next)
        if (n->type == XR_TYPE_SPACE_VELOCITY) {
            auto* v = (XrSpaceVelocity*)n; v->velocityFlags = 0;
            if (sp->kind != SP_HAND || base->kind == SP_HAND || base->kind == SP_VIEW || !(loc->locationFlags)) continue;
            int hd = sp->late && !sp->late->binds.empty() ? sp->late->binds[0].hand : sp->hand;
            Qt q = conj(world(base, t, &v2).q);
            V3 l = rot(q, t.hand[hd].vel), w = rot(q, t.hand[hd].avel);
            v->linearVelocity = {l.x, l.y, l.z}; v->angularVelocity = {w.x, w.y, w.z};
            v->velocityFlags = XR_SPACE_VELOCITY_LINEAR_VALID_BIT | XR_SPACE_VELOCITY_ANGULAR_VALID_BIT;
        }
}
static XrResult XRAPI_CALL rtLocateSpace(XrSpace s, XrSpace b, XrTime, XrSpaceLocation* loc) { locate(H<Space>(HV(s)), H<Space>(HV(b)), loc); return XR_SUCCESS; }
static XrResult XRAPI_CALL rtLocateSpaces(XrSession, const XrSpacesLocateInfo* li, XrSpaceLocations* out) {
    for (uint32_t i = 0; i < li->spaceCount && i < out->locationCount; i++) {
        XrSpaceLocation l{XR_TYPE_SPACE_LOCATION}; locate(H<Space>(HV(li->spaces[i])), H<Space>(HV(li->baseSpace)), &l);
        out->locations[i].locationFlags = l.locationFlags; out->locations[i].pose = l.pose;
    }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtLocateViews(XrSession h, const XrViewLocateInfo* li, XrViewState* vs, uint32_t cap, uint32_t* cnt, XrView* views) {
    *cnt = 2; if (cap == 0) return XR_SUCCESS; if (cap < 2) return XR_ERROR_SIZE_INSUFFICIENT;
    auto* sp = H<Space>(HV(li->space)); Track t = getTrack(); bool v;
    Pose head = mul(inv(world(sp, t, &v)), t.head);
    vs->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    for (int e = 0; e < 2; e++) {
        Pose eye{{}, {(e ? 0.5f : -0.5f) * t.ipd, 0, 0}};
        views[e].pose = toXr(mul(head, eye));
        // Headset reports left-eye tangents; the right eye is its mirror image.
        float L = t.fov[0] * OVERSCAN, R = t.fov[1] * OVERSCAN, U = t.fov[2] * OVERSCAN, D = t.fov[3] * OVERSCAN;
        if (e) { float l = L; L = -R; R = -l; }
        views[e].fov = {atanf(L), atanf(R), atanf(U), atanf(D)};
    }
    return XR_SUCCESS;
}

// ------------------------------------------------------------------ actions / input
static XrResult XRAPI_CALL rtCreateActionSet(XrInstance, const XrActionSetCreateInfo* ci, XrActionSet* out) { *out = (XrActionSet) new ActionSet{ci->actionSetName}; return XR_SUCCESS; }
static XrResult XRAPI_CALL rtDestroyActionSet(XrActionSet h) { delete H<ActionSet>(HV(h)); return XR_SUCCESS; }
static XrResult XRAPI_CALL rtCreateAction(XrActionSet set, const XrActionCreateInfo* ci, XrAction* out) {
    auto* a = new Action; a->set = H<ActionSet>(HV(set)); a->type = ci->actionType; a->name = ci->actionName;
    a->sub.assign(ci->subactionPaths, ci->subactionPaths + ci->countSubactionPaths);
    *out = (XrAction)a; return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtDestroyAction(XrAction h) { delete H<Action>(HV(h)); return XR_SUCCESS; }
static XrResult XRAPI_CALL rtSuggestInteractionProfileBindings(XrInstance i, const XrInteractionProfileSuggestedBinding* sb) {
    auto* in = H<Instance>(HV(i));
    in->suggested[sb->interactionProfile].assign(sb->suggestedBindings, sb->suggestedBindings + sb->countSuggestedBindings);
    LOG("bindings suggested for %s (%u)", in->paths[sb->interactionProfile].c_str(), sb->countSuggestedBindings);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtAttachSessionActionSets(XrSession h, const XrSessionActionSetsAttachInfo*) {
    auto* s = H<Session>(HV(h)); auto* in = s->inst;
    // Pick the profile closest to a Quest-style controller.
    const char* prefs[] = {"/interaction_profiles/oculus/touch_controller", "/interaction_profiles/meta/touch_controller_plus",
                           "/interaction_profiles/valve/index_controller", "/interaction_profiles/htc/vive_controller",
                           "/interaction_profiles/microsoft/motion_controller", "/interaction_profiles/khr/simple_controller"};
    XrPath prof = XR_NULL_PATH;
    for (auto p : prefs) { auto it = in->pathIds.find(p); if (it != in->pathIds.end() && in->suggested.count(it->second)) { prof = it->second; break; } }
    if (!prof && !in->suggested.empty()) prof = in->suggested.begin()->first;
    s->profile = prof;
    if (prof) for (auto& b : in->suggested[prof]) {
        auto* a = H<Action>(HV(b.action)); const std::string& p = in->paths[b.binding];
        int hand = p.find("/user/hand/right") == 0 ? 1 : 0;
        size_t k = p.find("/input/"), ko = p.find("/output/");
        if (k != std::string::npos) a->binds.push_back({hand, p.substr(k + 7)});
        else if (ko != std::string::npos) a->binds.push_back({hand, "out/" + p.substr(ko + 8)});   // vibration (/output/haptic)
        else continue;
        if (std::find(s->actions.begin(), s->actions.end(), a) == s->actions.end()) s->actions.push_back(a);
    }
    LOG("attached; using profile %s, %zu bound actions", prof ? in->paths[prof].c_str() : "(none)", s->actions.size());
    XrEventDataBuffer b{XR_TYPE_EVENT_DATA_BUFFER};
    auto* e = (XrEventDataInteractionProfileChanged*)&b; e->type = XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED; e->next = nullptr; e->session = h;
    std::lock_guard<std::mutex> l(g_evmx); g_events.push_back(b);
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtGetCurrentInteractionProfile(XrSession h, XrPath, XrInteractionProfileState* st) {
    st->interactionProfile = H<Session>(HV(h))->profile; return XR_SUCCESS;
}
static bool startsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
static float compValue(const Hand& H, const std::string& c, XrVector2f* v2) {
    if (v2) *v2 = {H.sx, H.sy};
    if (startsWith(c, "trigger") || startsWith(c, "select")) return H.trig;
    if (startsWith(c, "squeeze") || startsWith(c, "grip/click")) return H.grip;
    if (startsWith(c, "thumbstick") || startsWith(c, "trackpad") || startsWith(c, "joystick")) {
        if (c.find("/x") != std::string::npos) return H.sx;
        if (c.find("/y") != std::string::npos) return H.sy;
        if (c.find("/click") != std::string::npos) return H.stick;
        if (c.find("/touch") != std::string::npos) return (fabsf(H.sx) + fabsf(H.sy)) > 0.05f ? 1.f : 0.f;
        return sqrtf(H.sx * H.sx + H.sy * H.sy);
    }
    if (startsWith(c, "a/") || startsWith(c, "x/")) return H.a;
    if (startsWith(c, "b/") || startsWith(c, "y/")) return H.b;
    if (startsWith(c, "menu") || startsWith(c, "system")) return H.menu;
    return 0;
}
static XrResult XRAPI_CALL rtSyncActions(XrSession h, const XrActionsSyncInfo*) {
    auto* s = H<Session>(HV(h)); Track t = getTrack(); XrTime now = nowNs();
    static XrTime lastDbg = 0;   // debug (ARCLINK_INPUT_LOG=1): what the game reads, every 2 s
    if (envInt("ARCLINK_INPUT_LOG", 1) && now - lastDbg > 2000000000LL) { lastDbg = now;
        std::string line; char tmp[96];
        for (auto* a : s->actions) if (a->cur[1] || a->cur[2] || a->name.find("trigger") != std::string::npos || a->name.find("Trigger") != std::string::npos) {
            snprintf(tmp, sizeof tmp, "%s=%.2f/%.2f ", a->name.c_str(), a->cur[1], a->cur[2]); line += tmp; }
        LOG("input: hands valid %d/%d trig %.2f/%.2f | %s", t.hand[0].valid, t.hand[1].valid, t.hand[0].trig, t.hand[1].trig, line.c_str()); }
    for (auto* a : s->actions) for (int f = 0; f < 3; f++) {
        float val = 0; XrVector2f v2{0, 0};
        for (auto& b : a->binds) {
            if (f && b.hand != f - 1) continue;
            XrVector2f bv; float x = compValue(t.hand[b.hand], b.comp, &bv);
            // The Quest keeps its menu button for itself, so a click of the LEFT thumbstick acts as the game's menu button.
            if (b.hand == 0 && (startsWith(b.comp, "menu") || startsWith(b.comp, "system"))) x = std::max(x, t.hand[0].stick);
            if (fabsf(x) > fabsf(val)) val = x;
            if (bv.x * bv.x + bv.y * bv.y > v2.x * v2.x + v2.y * v2.y) v2 = bv;
        }
        if (a->type == XR_ACTION_TYPE_BOOLEAN_INPUT) val = val > 0.5f ? 1.f : 0.f;
        a->prev[f] = a->cur[f]; a->cur[f] = val; a->cur2[f] = v2;
        if (a->prev[f] != val) a->changed[f] = now;
    }
    return XR_SUCCESS;
}
static int filt(Session* s, XrPath p) {
    if (!p) return 0; const std::string& n = s->inst->paths[p];
    return n.find("right") != std::string::npos ? 2 : n.find("left") != std::string::npos ? 1 : 0;
}
static Session* g_lastSession = nullptr;
static XrResult XRAPI_CALL rtGetActionStateBoolean(XrSession h, const XrActionStateGetInfo* gi, XrActionStateBoolean* st) {
    auto* s = H<Session>(HV(h)); auto* a = H<Action>(HV(gi->action)); int f = filt(s, gi->subactionPath);
    st->currentState = a->cur[f] > 0.5f; st->changedSinceLastSync = (a->cur[f] > 0.5f) != (a->prev[f] > 0.5f);
    st->lastChangeTime = a->changed[f]; st->isActive = !a->binds.empty(); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtGetActionStateFloat(XrSession h, const XrActionStateGetInfo* gi, XrActionStateFloat* st) {
    auto* s = H<Session>(HV(h)); auto* a = H<Action>(HV(gi->action)); int f = filt(s, gi->subactionPath);
    st->currentState = a->cur[f]; st->changedSinceLastSync = a->cur[f] != a->prev[f];
    st->lastChangeTime = a->changed[f]; st->isActive = !a->binds.empty(); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtGetActionStateVector2f(XrSession h, const XrActionStateGetInfo* gi, XrActionStateVector2f* st) {
    auto* s = H<Session>(HV(h)); auto* a = H<Action>(HV(gi->action)); int f = filt(s, gi->subactionPath);
    st->currentState = a->cur2[f]; st->changedSinceLastSync = a->cur[f] != a->prev[f];
    st->lastChangeTime = a->changed[f]; st->isActive = !a->binds.empty(); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtGetActionStatePose(XrSession h, const XrActionStateGetInfo* gi, XrActionStatePose* st) {
    auto* a = H<Action>(HV(gi->action)); Track t = getTrack(); int f = filt(H<Session>(HV(h)), gi->subactionPath);
    bool act = false; for (auto& b : a->binds) if (!f || b.hand == f - 1) act |= t.hand[b.hand].valid;
    st->isActive = act || !a->binds.empty(); return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtEnumerateBoundSourcesForAction(XrSession h, const XrBoundSourcesForActionEnumerateInfo* ei, uint32_t cap, uint32_t* cnt, XrPath* out) {
    auto* s = H<Session>(HV(h)); auto* a = H<Action>(HV(ei->action)); std::vector<XrPath> v;
    for (auto& b : a->binds) v.push_back(s->inst->path(std::string(b.hand ? "/user/hand/right/input/" : "/user/hand/left/input/") + b.comp));
    return fill(cap, cnt, out, v);
}
static XrResult XRAPI_CALL rtGetInputSourceLocalizedName(XrSession h, const XrInputSourceLocalizedNameGetInfo* gi, uint32_t cap, uint32_t* cnt, char* buf) {
    return fillStr(cap, cnt, buf, H<Session>(HV(h))->inst->paths[gi->sourcePath]);
}
// Vibration: forward to the ArcLink server, which passes it to the headset's controllers.
static XrResult XRAPI_CALL rtApplyHapticFeedback(XrSession h, const XrHapticActionInfo* hi, const XrHapticBaseHeader* hb) {
    if (!hi || !hb || hb->type != XR_TYPE_HAPTIC_VIBRATION) return XR_SUCCESS;
    auto* s = H<Session>(HV(h)); auto* a = H<Action>(HV(hi->action)); const auto* v = (const XrHapticVibration*)hb;
    float amp = v->amplitude <= 0 ? 0.5f : std::min(1.f, v->amplitude);
    int ms = v->duration <= 0 ? 20 : (int)std::min<int64_t>(2000, v->duration / 1000000);   // XR_MIN_HAPTIC_DURATION -> short tick
    std::vector<int> hands;
    if (hi->subactionPath) hands.push_back(s->inst->paths[hi->subactionPath].find("right") != std::string::npos ? 1 : 0);
    else for (auto& bd : a->binds) if (std::find(hands.begin(), hands.end(), bd.hand) == hands.end()) hands.push_back(bd.hand);
    for (int hand : hands) { char m[48]; int n = snprintf(m, sizeof m, "HAP %d %.2f %d", hand, amp, ms); udpSend(9945 + portShift(), m, n); }
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL rtStopHapticFeedback(XrSession, const XrHapticActionInfo*) { return XR_SUCCESS; }

// ------------------------------------------------------------------ dispatch
static XrResult XRAPI_CALL rtGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn);
#define F(n) {"xr" #n, (PFN_xrVoidFunction)rt##n}
static const std::map<std::string, PFN_xrVoidFunction> kFns = {
    F(GetInstanceProcAddr), F(EnumerateInstanceExtensionProperties), F(EnumerateApiLayerProperties), F(CreateInstance), F(DestroyInstance),
    F(GetInstanceProperties), F(PollEvent), F(ResultToString), F(StructureTypeToString), F(StringToPath), F(PathToString),
    F(GetSystem), F(GetSystemProperties), F(EnumerateViewConfigurations), F(GetViewConfigurationProperties), F(EnumerateViewConfigurationViews),
    F(EnumerateEnvironmentBlendModes), F(GetD3D11GraphicsRequirementsKHR), F(ConvertWin32PerformanceCounterToTimeKHR), F(ConvertTimeToWin32PerformanceCounterKHR),
    F(CreateSession), F(DestroySession), F(BeginSession), F(EndSession), F(RequestExitSession),
    F(EnumerateSwapchainFormats), F(CreateSwapchain), F(DestroySwapchain), F(EnumerateSwapchainImages), F(AcquireSwapchainImage),
    F(WaitSwapchainImage), F(ReleaseSwapchainImage), F(WaitFrame), F(BeginFrame), F(EndFrame),
    F(EnumerateReferenceSpaces), F(CreateReferenceSpace), F(GetReferenceSpaceBoundsRect), F(CreateActionSpace), F(DestroySpace),
    F(LocateSpace), F(LocateSpaces), F(LocateViews), F(CreateActionSet), F(DestroyActionSet), F(CreateAction), F(DestroyAction),
    F(SuggestInteractionProfileBindings), F(AttachSessionActionSets), F(GetCurrentInteractionProfile), F(SyncActions),
    F(GetActionStateBoolean), F(GetActionStateFloat), F(GetActionStateVector2f), F(GetActionStatePose),
    F(EnumerateBoundSourcesForAction), F(GetInputSourceLocalizedName), F(ApplyHapticFeedback), F(StopHapticFeedback),
};
static XrResult XRAPI_CALL rtGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
    auto it = kFns.find(name);
    if (it == kFns.end()) { *fn = nullptr; LOG("unsupported function requested: %s", name); return XR_ERROR_FUNCTION_UNSUPPORTED; }
    *fn = it->second; return XR_SUCCESS;
}

extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo* li, XrNegotiateRuntimeRequest* rr) {
    if (!li || !rr || li->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO || rr->structType != XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST)
        return XR_ERROR_INITIALIZATION_FAILED;
    rr->runtimeInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    XrVersion mine = XR_MAKE_VERSION(1, 1, 43);
    rr->runtimeApiVersion = li->maxApiVersion < mine ? li->maxApiVersion : mine;
    rr->getInstanceProcAddr = rtGetInstanceProcAddr;
    LOG("negotiated with loader");
    return XR_SUCCESS;
}
