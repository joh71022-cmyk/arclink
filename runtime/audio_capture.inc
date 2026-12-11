// ArcLink audio capture -> UDP 127.0.0.1:9947 as [u32 rate][int16 L,R,...] packets of up to 10 ms.
//   game mode   : Windows "application loopback" - ONLY the game's own process tree (no other apps, no echo loops)
//   desktop mode: everything the PC plays (classic WASAPI loopback)
// Application loopback needs Windows 10 build 20348+; if it isn't available we fall back to desktop mode.
// Types below are from audioclientactivationparams.h (not shipped with MinGW).
enum AL_ACT_TYPE { AL_ACTIVATION_TYPE_DEFAULT = 0, AL_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1 };
enum AL_LOOP_MODE { AL_INCLUDE_TARGET_PROCESS_TREE = 0, AL_EXCLUDE_TARGET_PROCESS_TREE = 1 };
struct AL_PROCESS_LOOPBACK_PARAMS { DWORD TargetProcessId; AL_LOOP_MODE ProcessLoopbackMode; };
struct AL_ACTIVATION_PARAMS { AL_ACT_TYPE ActivationType; AL_PROCESS_LOOPBACK_PARAMS ProcessLoopbackParams; };

struct IALActivateOp : IUnknown { virtual HRESULT STDMETHODCALLTYPE GetActivateResult(HRESULT* hr, IUnknown** iface) = 0; };
struct IALCompletionHandler : IUnknown { virtual HRESULT STDMETHODCALLTYPE ActivateCompleted(IALActivateOp* op) = 0; };
static const GUID kIID_Completion = {0x41D949AB, 0x9862, 0x444A, {0x80, 0xF6, 0xC2, 0x61, 0x33, 0x4D, 0xA5, 0xEB}};
static const GUID kIID_Agile = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
static const GUID kIID_AudioClient = {0x1CB9AD4C, 0xDBFA, 0x4c32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};

struct ALHandler : IALCompletionHandler {
    LONG ref = 1; HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr); HRESULT hr = E_FAIL; IAudioClient* client = nullptr;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** p) override {
        if (r == __uuidof(IUnknown) || r == kIID_Completion || r == kIID_Agile) { *p = this; AddRef(); return S_OK; }
        *p = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref); if (!r) { CloseHandle(done); delete this; } return r; }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IALActivateOp* op) override {
        IUnknown* u = nullptr; HRESULT h2 = E_FAIL;
        op->GetActivateResult(&h2, &u); hr = h2;
        if (SUCCEEDED(h2) && u) u->QueryInterface(kIID_AudioClient, (void**)&client);
        if (u) u->Release();
        SetEvent(done); return S_OK; }
};
typedef HRESULT(WINAPI* PFN_ActivateAsync)(LPCWSTR, REFIID, PROPVARIANT*, IALCompletionHandler*, IALActivateOp**);

// Returns an initialized loopback IAudioClient capturing only `pid`'s process tree as 48 kHz stereo int16, or null.
static IAudioClient* openProcessLoopback(DWORD pid) {
    HMODULE m = LoadLibraryW(L"mmdevapi.dll"); if (!m) return nullptr;
    auto act = (PFN_ActivateAsync)GetProcAddress(m, "ActivateAudioInterfaceAsync"); if (!act) return nullptr;
    AL_ACTIVATION_PARAMS ap{AL_ACTIVATION_TYPE_PROCESS_LOOPBACK, {pid, AL_INCLUDE_TARGET_PROCESS_TREE}};
    PROPVARIANT pv; PropVariantInit(&pv); pv.vt = VT_BLOB; pv.blob.cbSize = sizeof ap; pv.blob.pBlobData = (BYTE*)&ap;
    auto* h = new ALHandler; IALActivateOp* op = nullptr;
    HRESULT hr = act(L"VAD\\Process_Loopback", kIID_AudioClient, &pv, h, &op);
    IAudioClient* c = nullptr;
    if (SUCCEEDED(hr) && WaitForSingleObject(h->done, 3000) == WAIT_OBJECT_0 && SUCCEEDED(h->hr) && h->client) {
        c = h->client; h->client = nullptr;
        WAVEFORMATEX wf{WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0};
        hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, 200000, 0, &wf, nullptr);
        if (FAILED(hr)) { LOG("audio: process loopback init failed %08x", (unsigned)hr); c->Release(); c = nullptr; }
    } else LOG("audio: process loopback unavailable (%08x / %08x)", (unsigned)hr, (unsigned)h->hr);
    if (op) op->Release(); h->Release();
    return c;
}

static std::atomic<bool> g_audioRun{false};
static void audioThread(bool gameOnly) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IAudioClient* ac = nullptr; IAudioCaptureClient* cap = nullptr; WAVEFORMATEX* wf = nullptr;
    bool isFloat = false; int ch = 2; uint32_t rate = 48000;
    if (gameOnly && (ac = openProcessLoopback(GetCurrentProcessId()))) LOG("audio: capturing only this game's sound (application loopback)");
    else {
        IMMDeviceEnumerator* en = nullptr; IMMDevice* dev = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)) ||
            FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac)) ||
            FAILED(ac->GetMixFormat(&wf)) || FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 200000, 0, wf, nullptr))) {
            LOG("audio loopback unavailable"); return; }
        isFloat = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                  (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((WAVEFORMATEXTENSIBLE*)wf)->SubFormat.Data1 == 3 && wf->wBitsPerSample == 32);
        ch = wf->nChannels; rate = wf->nSamplesPerSec;
        dev->Release(); en->Release();
        LOG("audio: capturing all PC sound %u Hz, %d ch", rate, ch);
    }
    if (FAILED(ac->GetService(__uuidof(IAudioCaptureClient), (void**)&cap))) { LOG("audio: no capture service"); ac->Release(); return; }
    ac->Start();
    std::vector<int16_t> pkt; pkt.reserve(2 + 960 * 2);
    while (g_audioRun) {
        Sleep(4);
        UINT32 n = 0;
        while (SUCCEEDED(cap->GetNextPacketSize(&n)) && n) {
            BYTE* d; UINT32 fr; DWORD fl;
            if (FAILED(cap->GetBuffer(&d, &fr, &fl, nullptr, nullptr))) break;
            bool silent = fl & AUDCLNT_BUFFERFLAGS_SILENT;
            for (UINT32 i = 0; i < fr; i += 480) {
                UINT32 k = std::min<UINT32>(480, fr - i);
                pkt.assign(2, 0); memcpy(pkt.data(), &rate, 4);
                for (UINT32 j = 0; j < k; j++) for (int c = 0; c < 2; c++) {
                    int cc = std::min(c, ch - 1); float v = 0;
                    if (!silent) v = isFloat ? ((float*)d)[(i + j) * ch + cc] : ((int16_t*)d)[(i + j) * ch + cc] / 32768.f;
                    pkt.push_back((int16_t)(std::max(-1.f, std::min(1.f, v)) * 32767));
                }
                udpSend(9947 + portShift(), pkt.data(), (int)(pkt.size() * 2));
            }
            cap->ReleaseBuffer(fr);
        }
    }
    ac->Stop(); cap->Release(); ac->Release(); if (wf) CoTaskMemFree(wf);
}
