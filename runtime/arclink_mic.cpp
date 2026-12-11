// Plays the headset microphone into VB-CABLE, so games hear it. The server pipes raw 48 kHz mono int16 into stdin.
// No browser involved. "arclink_mic.exe --test" plays a tone and records CABLE Output to prove the path works.
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <io.h>
#include <fcntl.h>
#include <cstdio>
#include <cmath>
#include <vector>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>
#include <string>
#pragma comment(lib, "ole32.lib")

static IMMDevice* findDevice(EDataFlow flow, const wchar_t* name) {
    IMMDeviceEnumerator* en = nullptr; IMMDeviceCollection* col = nullptr; IMMDevice* found = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) {
        UINT n = 0; col->GetCount(&n);
        for (UINT i = 0; i < n && !found; i++) {
            IMMDevice* d = nullptr; IPropertyStore* ps = nullptr; PROPVARIANT v; PropVariantInit(&v);
            col->Item(i, &d);
            if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.pwszVal && !wcsncmp(v.pwszVal, name, wcslen(name))) found = d;
            PropVariantClear(&v); if (ps) ps->Release(); if (!found) d->Release();
        }
        col->Release();
    }
    en->Release(); return found;
}
// Windows' own (undocumented, stable since Windows 7) interface for changing the default sound device.
interface DECLSPEC_UUID("f8679f50-850a-41cf-9c72-430f290290c8") IPolicyConfig : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
};
static const CLSID CLSID_PolicyConfig = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
static void setDefaultMic(const wchar_t* id) {
    IPolicyConfig* pc = nullptr;
    if (FAILED(CoCreateInstance(CLSID_PolicyConfig, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig), (void**)&pc))) return;
    pc->SetDefaultEndpoint(id, eConsole); pc->SetDefaultEndpoint(id, eCommunications); pc->Release();
}
static std::wstring savedFile() { wchar_t p[MAX_PATH]; GetEnvironmentVariableW(L"LOCALAPPDATA", p, MAX_PATH); return std::wstring(p) + L"\\ArcLink\\normal_mic.txt"; }
// Games use the Windows default microphone: make it CABLE Output while ArcLink runs, and remember the old one.
static void useCableAsMic() {
    IMMDeviceEnumerator* en = nullptr; if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return;
    IMMDevice* cur = nullptr; LPWSTR curId = nullptr; en->GetDefaultAudioEndpoint(eCapture, eConsole, &cur); if (cur) cur->GetId(&curId);
    IMMDevice* cab = findDevice(eCapture, L"CABLE Output"); LPWSTR cabId = nullptr; if (cab) cab->GetId(&cabId);
    if (cabId && (!curId || wcscmp(curId, cabId))) {
        if (curId) { FILE* f = _wfopen(savedFile().c_str(), L"w, ccs=UTF-8"); if (f) { fputws(curId, f); fclose(f); } }
        setDefaultMic(cabId);
    }
    if (curId) CoTaskMemFree(curId); if (cabId) CoTaskMemFree(cabId); if (cur) cur->Release(); if (cab) cab->Release(); en->Release();
}
static void restoreMic() {
    FILE* f = _wfopen(savedFile().c_str(), L"r, ccs=UTF-8"); if (!f) return;
    wchar_t id[512] = {0}; fgetws(id, 511, f); fclose(f); if (id[0]) setDefaultMic(id); _wremove(savedFile().c_str());
}

static IAudioClient* openStream(IMMDevice* d, WAVEFORMATEX* f) {
    IAudioClient* c = nullptr;
    if (FAILED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&c))) return nullptr;
    DWORD fl = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (FAILED(c->Initialize(AUDCLNT_SHAREMODE_SHARED, fl, 1000000, 0, f, nullptr))) { c->Release(); return nullptr; }   // 100 ms buffer, kept mostly empty
    return c;
}

static std::deque<short> g_q; static std::mutex g_mx; static std::atomic<bool> g_eof{false};
static void push(const short* p, size_t n) {
    std::lock_guard<std::mutex> l(g_mx);
    g_q.insert(g_q.end(), p, p + n);
    if (g_q.size() > 4800) g_q.erase(g_q.begin(), g_q.end() - 1920);   // over 100 ms behind: jump to the newest 40 ms
}

// --mute: silence the default speakers and remember which. --unmute: undo it. Speakers the user muted are left alone.
static std::wstring muteFile() { wchar_t p[MAX_PATH]; GetEnvironmentVariableW(L"LOCALAPPDATA", p, MAX_PATH); return std::wstring(p) + L"\\ArcLink\\muted_speakers.txt"; }
static void muteSpeakers(bool on) {
    IMMDeviceEnumerator* en = nullptr; if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return;
    IMMDevice* d = nullptr; wchar_t id[512] = {0};
    if (on) { LPWSTR w = nullptr; en->GetDefaultAudioEndpoint(eRender, eConsole, &d); if (d && SUCCEEDED(d->GetId(&w))) { wcsncpy(id, w, 511); CoTaskMemFree(w); } }
    else { FILE* f = _wfopen(muteFile().c_str(), L"r, ccs=UTF-8"); if (!f) return; fgetws(id, 511, f); fclose(f); en->GetDevice(id, &d); }
    IAudioEndpointVolume* v = nullptr; if (d) d->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&v);
    if (v && on) { BOOL was = FALSE; v->GetMute(&was); if (!was) { FILE* f = _wfopen(muteFile().c_str(), L"w, ccs=UTF-8"); if (f) { fputws(id, f); fclose(f); v->SetMute(TRUE, nullptr); } } }
    if (v && !on) { v->SetMute(FALSE, nullptr); }
    if (!on) _wremove(muteFile().c_str());
    if (v) v->Release(); if (d) d->Release(); en->Release();
}
int main(int argc, char** argv) {
    const bool test = argc > 1 && !strcmp(argv[1], "--test");
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (argc > 1 && !strcmp(argv[1], "--restore")) { restoreMic(); return 0; }
    if (argc > 1 && (!strcmp(argv[1], "--mute") || !strcmp(argv[1], "--unmute"))) { muteSpeakers(!strcmp(argv[1], "--mute")); return 0; }
    WAVEFORMATEX f{WAVE_FORMAT_PCM, 1, 48000, 96000, 2, 16, 0};
    IMMDevice* out = findDevice(eRender, L"CABLE Input");
    if (!out) { fprintf(stderr, "no CABLE Input device (install VB-CABLE)\n"); return 2; }
    IAudioClient* ac = openStream(out, &f); IAudioRenderClient* rc = nullptr;
    if (!ac || FAILED(ac->GetService(IID_PPV_ARGS(&rc))) || FAILED(ac->Start())) { fprintf(stderr, "could not open CABLE Input\n"); return 3; }

    IAudioClient* in = nullptr; IAudioCaptureClient* cc = nullptr; int peak = 0;
    if (!test) useCableAsMic();
    if (test) {
        IMMDevice* d = findDevice(eCapture, L"CABLE Output");
        if (!d || !(in = openStream(d, &f)) || FAILED(in->GetService(IID_PPV_ARGS(&cc))) || FAILED(in->Start())) { fprintf(stderr, "could not record CABLE Output\n"); return 4; }
    } else {
        _setmode(_fileno(stdin), _O_BINARY);
        std::thread([] { char b[4096]; int n, keep = 0;
            while ((n = _read(0, b + keep, sizeof b - keep)) > 0) { n += keep; push((short*)b, n / 2); keep = n & 1; if (keep) b[0] = b[n - 1]; }
            g_eof = true; }).detach();
    }
    UINT32 size = 0; ac->GetBufferSize(&size); double t = 0;
    for (int tick = 0; !g_eof && !(test && tick > 300); tick++) {
        if (test) { short tone[240]; for (short& s : tone) s = (short)(8000 * sin(t += 0.0576)); push(tone, 240); }
        UINT32 pad = 0; if (FAILED(ac->GetCurrentPadding(&pad))) return 5;   // device went away: the server starts us again
        UINT32 n;
        { std::lock_guard<std::mutex> l(g_mx); n = (UINT32)g_q.size(); }
        if (n > size - pad) n = size - pad;
        BYTE* p = nullptr;
        if (n && SUCCEEDED(rc->GetBuffer(n, &p))) {
            std::lock_guard<std::mutex> l(g_mx);
            for (UINT32 i = 0; i < n; i++) { ((short*)p)[i] = g_q.front(); g_q.pop_front(); }
            rc->ReleaseBuffer(n, 0);
        }
        if (cc) { UINT32 got = 0; BYTE* d; DWORD fl;
            while (SUCCEEDED(cc->GetNextPacketSize(&got)) && got && SUCCEEDED(cc->GetBuffer(&d, &got, &fl, nullptr, nullptr))) {
                for (UINT32 i = 0; i < got; i++) { int v = abs(((short*)d)[i]); if (v > peak) peak = v; }
                cc->ReleaseBuffer(got);
            } }
        Sleep(5);
    }
    if (test) { printf("CABLE Output heard peak %d\n%s\n", peak, peak > 1000 ? "PASS" : "FAIL"); return peak > 1000 ? 0 : 1; }
    return 0;
}
