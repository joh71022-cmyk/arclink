// ArcLink direct stream: game frame -> shared GPU texture -> Arc hardware H.264 encoder -> ArcLink server -> headset.
// Included into arclink_xr.cpp (single translation unit).
//
// Game thread (xrEndFrame): draws both eyes side by side into a keyed-mutex shared texture. It only tries the lock
// with a 0 ms timeout, so the game never waits on the encoder: if the encoder is still busy, that frame is skipped.
// Encoder thread: own D3D11 device on the same GPU, converts BGRA -> NV12 with the GPU video processor (no CPU copy),
// feeds the Media Foundation hardware H.264 encoder (Intel Quick Sync on Arc) in low-latency CBR mode, and sends the
// Annex-B bitstream to the server over localhost TCP (port 9948). The server can ask for a keyframe ('K') or a new
// bitrate ('B' + u32 bits/s).

// Encoder tuning, changed live by the server: quality-vs-speed (0..100), Intel low-power (VDEnc) mode, encode size %.
static std::atomic<int> g_qvs{50}, g_lowPower{1}, g_scalePct{100};
static std::atomic<bool> g_restartEnc{false};
static std::atomic<uint32_t> g_wantBitrate{30000000};   // what the server last asked for: new encoders start here

struct Direct {
    // game-device side
    ID3D11Texture2D* shared = nullptr; IDXGIKeyedMutex* kmGame = nullptr; ID3D11RenderTargetView* rtv = nullptr; HANDLE handle = nullptr;
    uint32_t W = 0, H = 0; LUID luid{}; bool sbs = true;   // sbs: left|right eye images (game) vs one normal picture (desktop)
    std::atomic<int> fresh{0}; std::atomic<bool> run{true}; std::thread th;
    std::atomic<uint32_t> bitrate{0};
    std::atomic<uint64_t> sent{0}, skipped{0}, submitted{0}, grabbed{0}, grabFail{0}, fed{0}, outputs{0}, bytes{0};
    uint32_t encW = 0, encH = 0;
    float meta[15] = {};   // render pose (quat, pos) + both eyes' fov tangents; written under the keyed mutex
};

// Set by the desktop streamer: mouse (x,y in 0..65535 of the screen, buttons bit0=left bit1=right) and wheel.
static void (*g_onMouse)(uint16_t x, uint16_t y, uint8_t buttons) = nullptr;
static void (*g_onWheel)(int16_t delta) = nullptr;
static void (*g_onKey)(uint16_t vk, uint8_t mods) = nullptr;

static void sendAll(SOCKET s, const void* p, int n) {
    const char* c = (const char*)p;
    while (n > 0) { int k = send(s, c, n, 0); if (k <= 0) throw 1; c += k; n -= k; }
}

static void encoderThread(Direct* d) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    // --- device on the same adapter as the game
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; IDXGIAdapter1* adapter = nullptr;
    { IDXGIFactory1* f = nullptr; CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f);
      for (UINT i = 0; f && f->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
          DXGI_ADAPTER_DESC1 ad; adapter->GetDesc1(&ad);
          if (ad.AdapterLuid.LowPart == d->luid.LowPart && ad.AdapterLuid.HighPart == d->luid.HighPart) break;
          adapter->Release(); adapter = nullptr; }
      if (f) f->Release(); }
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    HRESULT hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (adapter) adapter->Release();
    if (FAILED(hr)) { LOG("direct: encoder device failed %08x", (unsigned)hr); return; }
    { ID3D10Multithread* mt = nullptr; if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), (void**)&mt))) { mt->SetMultithreadProtected(TRUE); mt->Release(); } }
    // The stream must never wait behind the game's rendering on a shared GPU.
    { IDXGIDevice* dd = nullptr; if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd))) { HRESULT ph = dd->SetGPUThreadPriority(envInt("ARCLINK_ENC_GPU_PRIORITY", 7)); LOG("direct: encoder GPU priority %08x", (unsigned)ph); dd->Release(); } }

    ID3D11Texture2D* src = nullptr; IDXGIKeyedMutex* km = nullptr;
    if (FAILED(dev->OpenSharedResource(d->handle, __uuidof(ID3D11Texture2D), (void**)&src)) || FAILED(src->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&km))) {
        LOG("direct: cannot open shared frame"); return; }

    // --- GPU colour conversion BGRA -> NV12
    ID3D11VideoDevice* vdev = nullptr; ID3D11VideoContext* vctx = nullptr;
    dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&vdev); ctx->QueryInterface(__uuidof(ID3D11VideoContext), (void**)&vctx);
    const float scale = g_scalePct.load() / 100.f;
    const uint32_t EW = ((uint32_t)(d->W * scale) + 15) & ~15u, EH = ((uint32_t)(d->H * scale) + 15) & ~15u;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {72, 1}, d->W, d->H, {72, 1}, EW, EH, D3D11_VIDEO_USAGE_OPTIMAL_SPEED};
    ID3D11VideoProcessorEnumerator* ven = nullptr; ID3D11VideoProcessor* vp = nullptr; ID3D11VideoProcessorInputView* inView = nullptr;
    if (!vdev || FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &ven)) || FAILED(vdev->CreateVideoProcessor(ven, 0, &vp))) { LOG("direct: no video processor"); return; }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{0, D3D11_VPIV_DIMENSION_TEXTURE2D}; vdev->CreateVideoProcessorInputView(src, ven, &ivd, &inView);
    const int RING = 4; ID3D11Texture2D* nv12[RING] = {}; ID3D11VideoProcessorOutputView* outView[RING] = {};
    for (int i = 0; i < RING; i++) {
        D3D11_TEXTURE2D_DESC td{EW, EH, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER};
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &nv12[i]))) { td.BindFlags = D3D11_BIND_RENDER_TARGET; dev->CreateTexture2D(&td, nullptr, &nv12[i]); }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{D3D11_VPOV_DIMENSION_TEXTURE2D}; vdev->CreateVideoProcessorOutputView(nv12[i], ven, &ovd, &outView[i]);
    }
    // full-range BT.709 in, limited-range BT.709 out (what browsers expect for H.264)
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE csIn{}; csIn.YCbCr_Matrix = 1; csIn.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE csOut{}; csOut.YCbCr_Matrix = 1; csOut.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    vctx->VideoProcessorSetStreamColorSpace(vp, 0, &csIn); vctx->VideoProcessorSetOutputColorSpace(vp, &csOut);

    // --- hardware H.264 encoder MFT
    UINT token = 0; IMFDXGIDeviceManager* mgr = nullptr; MFCreateDXGIDeviceManager(&token, &mgr); mgr->ResetDevice(dev, token);
    MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** acts = nullptr; UINT32 nActs = 0;
    MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &outInfo, &acts, &nActs);
    IMFTransform* mft = nullptr;
    for (UINT i = 0; i < nActs; i++) { if (!mft) acts[i]->ActivateObject(__uuidof(IMFTransform), (void**)&mft);
        if (i == 0) { WCHAR name[128] = L"?"; UINT32 len; acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 128, &len); LOG("direct: encoder %ls", name); }
        acts[i]->Release(); }
    CoTaskMemFree(acts);
    if (!mft) { LOG("direct: no hardware H.264 encoder found"); return; }
    { IMFAttributes* a = nullptr; mft->GetAttributes(&a); if (a) { a->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE); a->SetUINT32(MF_LOW_LATENCY, TRUE); a->Release(); } }
    hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr);
    if (FAILED(hr)) LOG("direct: SET_D3D_MANAGER %08x", (unsigned)hr);

    ICodecAPI* api = nullptr; static const GUID kIID_ICodecAPI = {0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};
    mft->QueryInterface(kIID_ICodecAPI, (void**)&api);
    auto setU = [&](const GUID& g, UINT32 v) -> HRESULT { if (!api) return E_FAIL; VARIANT x; VariantInit(&x); x.vt = VT_UI4; x.ulVal = v; return api->SetValue(&g, &x); };
    auto setB = [&](const GUID& g, bool v) { if (!api) return; VARIANT x; VariantInit(&x); x.vt = VT_BOOL; x.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE; api->SetValue(&g, &x); };
    // Low-power (VDEnc) mode: Intel's fixed-function encoder, which doesn't compete with the game for GPU cores.
    if (api && api->IsSupported(&CODECAPI_AVEncLowPowerEncoder) == S_OK) { setU(CODECAPI_AVEncLowPowerEncoder, g_lowPower.load() ? 1 : 0); LOG("direct: low-power (VDEnc) encoding %s", g_lowPower.load() ? "on" : "off"); }
    else LOG("direct: low-power encoding not offered by this encoder");
    setU(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
    setU(CODECAPI_AVEncCommonMeanBitRate, d->bitrate);
    setB(CODECAPI_AVLowLatencyMode, true);
    setU(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    setU(CODECAPI_AVEncMPVGOPSize, (UINT32)HZ * 60);          // keyframes only when a headset asks (lost data) or once a minute: big periodic keyframes cause Wi-Fi stutter
    setU(CODECAPI_AVEncCommonQualityVsSpeed, (UINT32)g_qvs.load());   // 0 = fastest ... 100 = best quality
    setU(CODECAPI_AVEncCommonBufferSize, d->bitrate / 12);          // ~80 ms of video: keyframes can't burst big enough to stall the Wi-Fi
    LOG("direct: encoder quality %d, buffer %u kbit", g_qvs.load(), d->bitrate / 8000);

    IMFMediaType* ot = nullptr; MFCreateMediaType(&ot);
    ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); ot->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    ot->SetUINT32(MF_MT_AVG_BITRATE, d->bitrate); MFSetAttributeSize(ot, MF_MT_FRAME_SIZE, EW, EH);
    MFSetAttributeRatio(ot, MF_MT_FRAME_RATE, HZ, 1); MFSetAttributeRatio(ot, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive); ot->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    hr = mft->SetOutputType(0, ot, 0); if (FAILED(hr)) LOG("direct: SetOutputType %08x", (unsigned)hr);
    IMFMediaType* it = nullptr; MFCreateMediaType(&it);
    it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(it, MF_MT_FRAME_SIZE, EW, EH); MFSetAttributeRatio(it, MF_MT_FRAME_RATE, HZ, 1);
    it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = mft->SetInputType(0, it, 0); if (FAILED(hr)) LOG("direct: SetInputType %08x", (unsigned)hr);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0); mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    IMFMediaEventGenerator* gen = nullptr; mft->QueryInterface(__uuidof(IMFMediaEventGenerator), (void**)&gen);
    LOG("direct: encoding %ux%u (from %ux%u) H.264 @ %d fps, %u Mbps", EW, EH, d->W, d->H, HZ, (unsigned)(d->bitrate / 1000000));

    SOCKET sock = INVALID_SOCKET; DWORD lastTry = 0; int needInput = 0; uint32_t frameNo = 0, ring = 0, curBitrate = d->bitrate;
    std::vector<uint8_t> seqHeader; bool needKey = true;
    DWORD lastGrab = GetTickCount(); const DWORD startedAt = lastGrab;
    struct Pend { uint32_t slot; std::array<float, 15> meta; };
    std::deque<Pend> pending; std::deque<std::array<float, 15>> inFlight;   // frames waiting / inside the encoder, with their poses
    auto connectServer = [&] {
        if (sock != INVALID_SOCKET || GetTickCount() - lastTry < 1000) return;
        lastTry = GetTickCount();
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((u_short)(9948 + portShift())); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(s, (sockaddr*)&a, sizeof a) == 0) { BOOL nd = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&nd, sizeof nd);
            send(s, d->sbs ? "G" : "D", 1, 0);   // say who we are: a game (G) always wins over the desktop streamer (D)
            u_long nb = 1; ioctlsocket(s, FIONBIO, &nb); sock = s; needKey = true; LOG("direct: connected to ArcLink server"); }
        else closesocket(s);
    };
    std::string cmdBuf;   // commands from the server are framed by their first byte; keep partial messages until complete
    auto pollCommands = [&] {
        if (sock == INVALID_SOCKET) return;
        char b[256]; int n = recv(sock, b, sizeof b, 0);
        if (n == 0 || (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK)) { closesocket(sock); sock = INVALID_SOCKET; cmdBuf.clear(); return; }
        if (n > 0) cmdBuf.append(b, n);
        while (!cmdBuf.empty()) {
            unsigned char c = (unsigned char)cmdBuf[0];
            size_t need = c == 'K' || c == 'Q' ? 1 : c == 'S' ? 4 : c == 'B' ? 5 : c == 'M' ? 6 : c == 'W' ? 3 : c == 'Y' ? 4 : 0;
            if (!need) { cmdBuf.erase(0, 1); continue; }          // unknown byte: resync
            if (cmdBuf.size() < need) break;                      // wait for the rest of this message
            const char* m = cmdBuf.data();
            if (c == 'K') needKey = true;
            else if (c == 'Q') g_quitRequested = true;
            else if (c == 'S') { int nq = (uint8_t)m[1], nl2 = (uint8_t)m[2] ? 1 : 0, ns = std::max(50, std::min(100, (int)(uint8_t)m[3]));
                if (nq != g_qvs.load() || nl2 != g_lowPower.load() || ns != g_scalePct.load()) { g_qvs = nq; g_lowPower = nl2; g_scalePct = ns; g_restartEnc = true;
                    LOG("direct: new encoder settings quality %d lowpower %d scale %d%%", nq, nl2, ns); } }
            else if (c == 'M') { uint16_t x, y; memcpy(&x, m + 1, 2); memcpy(&y, m + 3, 2); if (g_onMouse) g_onMouse(x, y, (uint8_t)m[5]); }
            else if (c == 'Y') { uint16_t vk; memcpy(&vk, m + 1, 2); if (g_onKey) g_onKey(vk, (uint8_t)m[3]); }
            else if (c == 'W') { int16_t dl; memcpy(&dl, m + 1, 2); if (g_onWheel) g_onWheel(dl); }
            else if (c == 'B') { uint32_t br; memcpy(&br, m + 1, 4); if (br >= 2000000 && br <= 250000000) { d->bitrate = br; g_wantBitrate = br; } }
            cmdBuf.erase(0, need);
        }
    };
    auto drain = [&] {
        MFT_OUTPUT_DATA_BUFFER ob{}; DWORD st = 0;
        hr = mft->ProcessOutput(0, 1, &ob, &st);
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) { IMFMediaType* t = nullptr; if (SUCCEEDED(mft->GetOutputAvailableType(0, 0, &t))) { mft->SetOutputType(0, t, 0); t->Release(); } return; }
        if (FAILED(hr) || !ob.pSample) { if (ob.pEvents) ob.pEvents->Release(); return; }
        d->outputs++;
        IMFMediaBuffer* buf = nullptr; ob.pSample->ConvertToContiguousBuffer(&buf);
        BYTE* p = nullptr; DWORD len = 0; buf->Lock(&p, nullptr, &len);
        UINT32 key = 0; ob.pSample->GetUINT32(MFSampleExtension_CleanPoint, &key);
        if (seqHeader.empty()) { IMFMediaType* t = nullptr; if (SUCCEEDED(mft->GetOutputCurrentType(0, &t))) { UINT32 sz = 0;
            if (SUCCEEDED(t->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &sz)) && sz) { seqHeader.resize(sz); t->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, seqHeader.data(), sz, nullptr); } t->Release(); } }
        // Browsers need SPS/PPS in front of every keyframe; add them if the encoder didn't.
        bool hasSps = false; for (DWORD i = 0; i + 4 < len && i < 64; i++) if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] & 0x1f) == 7) { hasSps = true; break; }
        uint32_t pre = (key && !hasSps) ? (uint32_t)seqHeader.size() : 0;
        if (sock != INVALID_SOCKET) {
            std::array<float, 15> meta{}; bool hasMeta = d->sbs && !inFlight.empty(); if (!inFlight.empty()) { meta = inFlight.front(); inFlight.pop_front(); }
            uint32_t mlen = hasMeta ? 60 : 0;
            uint8_t hdr[16]; uint32_t total = mlen + pre + len; memcpy(hdr, &total, 4); hdr[4] = (key ? 1 : 0) | (d->sbs ? 2 : 0) | (hasMeta ? 4 : 0); hdr[5] = hdr[6] = hdr[7] = 0;
            uint16_t w = (uint16_t)EW, h = (uint16_t)EH; memcpy(hdr + 8, &w, 2); memcpy(hdr + 10, &h, 2); memcpy(hdr + 12, &frameNo, 4);
            u_long nb = 0; ioctlsocket(sock, FIONBIO, &nb);
            try { sendAll(sock, hdr, 16); if (mlen) sendAll(sock, meta.data(), 60); if (pre) sendAll(sock, seqHeader.data(), (int)pre); sendAll(sock, p, (int)len); d->sent++; d->bytes += total; }
            catch (...) { closesocket(sock); sock = INVALID_SOCKET; }
            if (sock != INVALID_SOCKET) { nb = 1; ioctlsocket(sock, FIONBIO, &nb); }
        }
        buf->Unlock(); buf->Release(); ob.pSample->Release(); if (ob.pEvents) ob.pEvents->Release();
    };
    // Grab: as soon as the game hands over a frame, convert it to NV12 and give the shared texture straight back,
    // so the game can write the next frame while the encoder is still busy. Up to 2 frames wait; older ones are dropped.
    auto grab = [&] {
        if (km->AcquireSync(1, 0) != S_OK) { d->grabFail++; Sleep(1); return; }   // not ready yet: wait a moment instead of spinning
        d->grabbed++;
        D3D11_VIDEO_PROCESSOR_STREAM vs{TRUE}; vs.pInputSurface = inView;
        vctx->VideoProcessorBlt(vp, outView[ring], 0, 1, &vs);
        ctx->Flush();                                   // start the conversion now, don't let it sit in a queue
        d->fresh = 0;          // clear the flag WHILE we still hold the frame: after the release the game may immediately post the next one
        km->ReleaseSync(0); lastGrab = GetTickCount();
        Pend pe; pe.slot = ring; memcpy(pe.meta.data(), d->meta, sizeof d->meta); pending.push_back(pe); ring = (ring + 1) % RING;
        while (pending.size() > 2) pending.pop_front();
    };
    auto feed = [&] {
        uint32_t slot = pending.front().slot; auto meta = pending.front().meta; pending.pop_front();
        // Intel's encoder ignores bitrate changes while running (they return S_FALSE), so a big change restarts it.
        // Backing off happens quickly (the Wi-Fi is struggling); going up waits, because each restart costs a moment.
        { const float want = (float)d->bitrate / curBitrate; const DWORD age = GetTickCount() - startedAt;
          if ((want < 0.75f && age > 2000) || (want > 1.25f && age > 8000)) { LOG("direct: bitrate %u -> %u Mbps", curBitrate / 1000000, d->bitrate.load() / 1000000); curBitrate = d->bitrate; g_restartEnc = true; } }
        if (needKey) { setU(CODECAPI_AVEncVideoForceKeyFrame, 1); needKey = false; }
        IMFMediaBuffer* mb = nullptr; IMFSample* smp = nullptr;
        MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12[slot], 0, FALSE, &mb); MFCreateSample(&smp); smp->AddBuffer(mb);
        smp->SetSampleTime((LONGLONG)frameNo * 10000000LL / HZ); smp->SetSampleDuration(10000000LL / HZ);
        hr = mft->ProcessInput(0, smp, 0);
        if (FAILED(hr)) LOG("direct: ProcessInput %08x", (unsigned)hr); else { needInput--; frameNo++; inFlight.push_back(meta); d->fed++; }
        smp->Release(); mb->Release();
    };

    timeBeginPeriod(1);   // 1 ms sleeps really mean 1 ms
    { PROCESS_POWER_THROTTLING_STATE pt{1, 4, 0}; SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt); }   // keep that true when the game window is hidden (4 = ignore-timer-resolution, turned off)
    DWORD lastStat = GetTickCount(), lastSec = GetTickCount(); uint64_t sBytes = 0, sSent = 0, sSub = 0, sSkip = 0, sGrab = 0; uint64_t pSub = 0, pGrab = 0, pGF = 0, pFed = 0, pOut = 0;
    d->encW = EW; d->encH = EH;
    while (d->run) {
        if (GetTickCount() - lastSec >= 1000) { DWORD dt = GetTickCount() - lastSec; lastSec = GetTickCount();
            uint64_t by = d->bytes.load(), se = d->sent.load(), su = d->submitted.load() , sk = d->skipped.load(), gr = d->grabbed.load();
            char m[160]; int ln = snprintf(m, sizeof m, "STAT %u %u %.1f %.1f %.1f %.1f %.1f %u %d %d", d->encW, d->encH, (by - sBytes) * 8.0 / dt / 1000.0,
                (se - sSent) * 1000.0 / dt, (su - sSub) * 1000.0 / dt, (sk - sSkip) * 1000.0 / dt, (gr - sGrab) * 1000.0 / dt, d->bitrate.load(), g_qvs.load(), g_lowPower.load());
            udpSend(9945 + portShift(), m, ln); sBytes = by; sSent = se; sSub = su; sSkip = sk; sGrab = gr; }
        if (GetTickCount() - lastStat > 5000) { lastStat = GetTickCount();
            uint64_t cSub = d->submitted.load(), cGrab = d->grabbed.load(), cGF = d->grabFail.load(), cFed = d->fed.load(), cOut = d->outputs.load();
            LOG("pipeline 5s: submitted %llu, game-side busy %llu, grabbed %llu, grab-wait %llu, encoded-in %llu, encoded-out %llu, sent %llu, needInput %d, pending %d",
                (unsigned long long)(cSub - pSub), (unsigned long long)d->skipped.load(), (unsigned long long)(cGrab - pGrab), (unsigned long long)(cGF - pGF),
                (unsigned long long)(cFed - pFed), (unsigned long long)(cOut - pOut), (unsigned long long)d->sent.load(), needInput, (int)pending.size());
            pSub = cSub; pGrab = cGrab; pGF = cGF; pFed = cFed; pOut = cOut; }
        connectServer(); pollCommands();
        // Watchdog: if no frame was taken for 0.4 s although the game keeps submitting, force a look at the shared frame.
        if (!d->fresh && sock != INVALID_SOCKET && GetTickCount() - lastGrab > 400) { d->fresh = 1; lastGrab = GetTickCount(); }
        if (d->fresh && sock != INVALID_SOCKET) grab();
        IMFMediaEvent* ev = nullptr;
        hr = gen ? gen->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev) : E_FAIL;
        if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            if (d->fresh && sock != INVALID_SOCKET) grab();
            if (needInput > 0 && !pending.empty()) feed();
            else if (!d->fresh) Sleep(1);
            continue;
        }
        if (FAILED(hr)) { LOG("direct: encoder event error %08x", (unsigned)hr); break; }
        MediaEventType t = MEUnknown; ev->GetType(&t); ev->Release();
        if (t == METransformNeedInput) needInput++;
        else if (t == METransformHaveOutput) drain();
    }
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    if (sock != INVALID_SOCKET) closesocket(sock);
    if (gen) gen->Release(); if (api) api->Release(); mft->Release(); ot->Release(); it->Release(); mgr->Release();
    for (int i = 0; i < RING; i++) { if (outView[i]) outView[i]->Release(); if (nv12[i]) nv12[i]->Release(); }
    if (inView) inView->Release(); vp->Release(); ven->Release(); vctx->Release(); vdev->Release();
    km->Release(); src->Release(); ctx->Release(); dev->Release();
    LOG("direct: stopped (%llu frames sent, %llu game frames skipped)", (unsigned long long)d->sent.load(), (unsigned long long)d->skipped.load());
}

static Direct* startDirect(ID3D11Device* gdev, uint32_t W, uint32_t H, bool sbs) {
    auto* d = new Direct; d->W = W; d->H = H; d->sbs = sbs; d->bitrate = g_wantBitrate.load();
    D3D11_TEXTURE2D_DESC td{W, H, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX};
    IDXGIResource* r = nullptr;
    if (FAILED(gdev->CreateTexture2D(&td, nullptr, &d->shared)) || FAILED(d->shared->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&d->kmGame)) ||
        FAILED(d->shared->QueryInterface(__uuidof(IDXGIResource), (void**)&r)) || FAILED(r->GetSharedHandle(&d->handle))) {
        LOG("direct: could not create shared frame"); if (r) r->Release(); delete d; return nullptr; }
    r->Release();
    gdev->CreateRenderTargetView(d->shared, nullptr, &d->rtv);
    { IDXGIDevice* dd = nullptr; IDXGIAdapter* ad = nullptr; DXGI_ADAPTER_DESC desc{};
      gdev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd); dd->GetAdapter(&ad); ad->GetDesc(&desc); d->luid = desc.AdapterLuid; ad->Release(); dd->Release(); }
    d->th = std::thread(encoderThread, d);
    return d;
}
static void stopDirect(Direct*& d) {
    if (!d) return;
    d->run = false; if (d->th.joinable()) d->th.join();
    if (d->rtv) d->rtv->Release(); if (d->kmGame) d->kmGame->Release(); if (d->shared) d->shared->Release();
    delete d; d = nullptr;
}
