// ArcLink for Quest: native OpenXR client.
// Finds the ArcLink PC on Wi-Fi, decodes its H.264 stream in hardware (MediaCodec -> AImageReader -> GL external texture),
// shows it with timewarp, sends head/controller tracking back, plays game audio and controller vibration,
// and has its own menu on the left â˜° button (the browser could never see that button).
#include <android_native_app_glue.h>
#include <android/log.h>
#include <android/hardware_buffer.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkImageReader.h>
#include <aaudio/AAudio.h>
#include <android/imagedecoder.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <jni.h>
#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>
#include <time.h>
#define XR_USE_TIMESPEC
#include <openxr/openxr_platform.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include "font.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "ArcLink", __VA_ARGS__)
static double nowSec() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

// ============================================================ small math
struct V3 { float x, y, z; };
struct Q4 { float x, y, z, w; };
static V3 add(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static V3 sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static V3 mul(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 qrot(Q4 q, V3 v) {   // rotate v by q
    V3 u{q.x, q.y, q.z}; float s = q.w;
    V3 c1{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    V3 c2{u.y * c1.z - u.z * c1.y, u.z * c1.x - u.x * c1.z, u.x * c1.y - u.y * c1.x};
    return add(v, add(mul(c1, 2 * s), mul(c2, 2)));
}
struct M4 { float m[16]; };   // column-major
static M4 mmul(const M4& a, const M4& b) { M4 r; for (int c = 0; c < 4; c++) for (int rr = 0; rr < 4; rr++) { float s = 0; for (int k = 0; k < 4; k++) s += a.m[k * 4 + rr] * b.m[c * 4 + k]; r.m[c * 4 + rr] = s; } return r; }
static M4 mpose(Q4 q, V3 p, V3 scale = {1, 1, 1}) {
    float x = q.x, y = q.y, z = q.z, w = q.w; M4 r{};
    r.m[0] = (1 - 2 * (y * y + z * z)) * scale.x; r.m[1] = (2 * (x * y + z * w)) * scale.x; r.m[2] = (2 * (x * z - y * w)) * scale.x;
    r.m[4] = (2 * (x * y - z * w)) * scale.y; r.m[5] = (1 - 2 * (x * x + z * z)) * scale.y; r.m[6] = (2 * (y * z + x * w)) * scale.y;
    r.m[8] = (2 * (x * z + y * w)) * scale.z; r.m[9] = (2 * (y * z - x * w)) * scale.z; r.m[10] = (1 - 2 * (x * x + y * y)) * scale.z;
    r.m[12] = p.x; r.m[13] = p.y; r.m[14] = p.z; r.m[15] = 1; return r;
}
static M4 mview(Q4 q, V3 p) {   // inverse of a rigid pose
    Q4 qi{-q.x, -q.y, -q.z, q.w}; V3 t = qrot(qi, mul(p, -1)); return mpose(qi, t);
}
static M4 mproj(XrFovf f, float n, float fa) {
    float l = tanf(f.angleLeft), r = tanf(f.angleRight), u = tanf(f.angleUp), d = tanf(f.angleDown);
    M4 m{}; m.m[0] = 2 / (r - l); m.m[5] = 2 / (u - d); m.m[8] = (r + l) / (r - l); m.m[9] = (u + d) / (u - d);
    m.m[10] = -(fa + n) / (fa - n); m.m[11] = -1; m.m[14] = -2 * fa * n / (fa - n); return m;
}
static Q4 yawQ(float yaw) { return {0, sinf(yaw / 2), 0, cosf(yaw / 2)}; }
static float yawOf(Q4 q) { return atan2f(2 * (q.w * q.y + q.x * q.z), 1 - 2 * (q.y * q.y + q.x * q.x)); }

// ============================================================ shared state
static std::atomic<bool> g_quit{false};
static std::mutex g_sendMx;
static int g_sock = -1;
static std::atomic<bool> g_connected{false};
static std::string g_pcName, g_pcIp;
static std::mutex g_stMx;          // guards the fields below
static std::string g_status = "Looking for your PC on Wi-Fi...";
static std::string g_loadName; static int g_loadStage = 0; static double g_loadSince = 0;   // a game is starting on the PC
static std::string g_verdict, g_preset = "auto", g_app;
static bool g_gameActive = false;
static std::atomic<bool> g_want90{false};   // frame rate setting, readable from the network thread
static std::atomic<bool> g_peek{false};   // looking at the PC desktop while a game is running
static float g_mbps = 0, g_fps = 0;
struct Game { std::string id, name; };
static std::vector<Game> g_games;
struct Mod { std::string game, gameName, kind, id, name, desc; bool on; };
static std::vector<Mod> g_mods;       // from the PC's mod store (mods and mod packs)
static std::string g_modMsg;
static const int APP_VERSION = 26; static int g_newApp = 0; static std::string g_appUrl;   // set when the PC has a newer headset app
static int g_modPage = 0; static std::string g_storeGame;
static std::atomic<int> g_uiDirty{1};
struct Hap { int hand; float amp; float ms; };
static std::vector<Hap> g_haps;
static std::string g_dataDir;
static std::map<std::string, bool> g_artAsked;           // cover art already requested
static void artPacket(const uint8_t* p, size_t n);

static void sendFrame(char kind, const std::string& body) {
    std::lock_guard<std::mutex> l(g_sendMx);
    if (g_sock < 0) return;
    uint32_t len = (uint32_t)body.size() + 1; char h[5]; memcpy(h, &len, 4); h[4] = kind;
    std::string out(h, 5); out += body;
    const char* p = out.data(); size_t left = out.size();
    while (left) {
        ssize_t n = send(g_sock, p, left, MSG_NOSIGNAL);
        if (n <= 0) { if (left != out.size()) shutdown(g_sock, SHUT_RDWR); return; }   // half a message would scramble the stream: reconnect instead
        p += n; left -= n;
    }
}
static void sendJson(const std::string& j) { sendFrame('J', j); }
static std::string jsonEsc(const std::string& in) { std::string o; for (unsigned char c : in) { if (c == '"' || c == '\\') { o += '\\'; o += (char)c; } else if (c == '\n') o += "\\n"; else if (c >= 32 && c < 127) o += (char)c; } return o; }
// Send this app's last crash report (and recent own log) to the PC, which saves it to quest_crash.log.
static void sendCrashLog() {
    static bool done = false; if (done) return; done = true;
    std::string out;
    for (const char* cmd : {"logcat -d -b crash -t 300 2>/dev/null", "logcat -d -t 400 ArcLink:V AndroidRuntime:E DEBUG:V libc:E *:S 2>/dev/null"}) {
        FILE* f = popen(cmd, "r"); if (!f) continue; char buf[1024]; out += std::string("=== ") + cmd + "\n";
        while (fgets(buf, sizeof buf, f) && out.size() < 120000) out += buf;
        pclose(f);
    }
    sendJson("{\"type\":\"crashlog\",\"text\":\"" + jsonEsc(out) + "\"}");
}

// --- tiny JSON field readers (the server's messages are flat and trusted to be well-formed) ---
static bool jStr(const std::string& s, const char* key, std::string& out, size_t from = 0) {
    std::string k = std::string("\"") + key + "\":"; size_t i = s.find(k, from); if (i == std::string::npos) return false;
    i += k.size(); if (i >= s.size() || s[i] != '"') return false; i++;
    std::string r; while (i < s.size() && s[i] != '"') { if (s[i] == '\\' && i + 1 < s.size()) { i++; if (s[i] == 'u' && i + 4 < s.size()) { r += '?'; i += 4; } else r += s[i]; } else r += s[i]; i++; }
    out = r; return true;
}
static bool jNum(const std::string& s, const char* key, double& out, size_t from = 0) {
    std::string k = std::string("\"") + key + "\":"; size_t i = s.find(k, from); if (i == std::string::npos) return false;
    out = atof(s.c_str() + i + k.size()); return true;
}
static bool jBool(const std::string& s, const char* key, bool& out) {
    std::string k = std::string("\"") + key + "\":"; size_t i = s.find(k); if (i == std::string::npos) return false;
    out = s.compare(i + k.size(), 4, "true") == 0; return true;
}
static std::string jEsc(const std::string& s) { std::string r; for (char c : s) { if (c == '"' || c == '\\') r += '\\'; if ((unsigned char)c >= 32) r += c; } return r; }

// ============================================================ audio (AAudio, low latency)
static std::mutex g_aMx;
static std::vector<int16_t> g_aRing(48000 * 2);   // 0.5 s stereo
static size_t g_aR = 0, g_aW = 0; static bool g_aStarted = false;
static AAudioStream* g_aStream = nullptr; static int g_aRate = 0;
struct Sfx { float f0, f1, dur, vol, t, ph; };   // one soft synth note: glides f0 -> f1 over dur seconds; t < 0 = not started yet
static std::vector<Sfx> g_sfx;
static std::atomic<float> g_vol{1.f};   // headset volume setting
static aaudio_data_callback_result_t audioCb(AAudioStream*, void*, void* data, int32_t frames) {
    int16_t* o = (int16_t*)data; std::lock_guard<std::mutex> l(g_aMx); size_t L = g_aRing.size();
    // Wi-Fi delivers sound in bursts. Never cut to silence in one sample (that is the crackle): fade out on a gap, fade back in,
    // and keep the buffer near its target by dropping or repeating one sample in 200 instead of jumping.
    static float gain = 0; static int16_t last[2] = {0, 0}; static int tick = 0;
    const size_t target = (size_t)(g_aRate > 0 ? g_aRate : 48000) * 6 / 100;   // 60 ms
    for (int i = 0; i < frames; i++) {
        size_t fill = ((g_aW - g_aR + L) % L) / 2;
        if (g_aStarted && fill == 0) g_aStarted = false;
        if (g_aStarted) {
            bool repeat = false;
            if (++tick >= 200) { tick = 0; if (fill > target * 3 / 2 && fill > 2) g_aR = (g_aR + 2) % L; else if (fill < target / 2) repeat = true; }
            if (!repeat) { last[0] = g_aRing[g_aR]; last[1] = g_aRing[(g_aR + 1) % L]; g_aR = (g_aR + 2) % L; }
            gain = std::min(1.f, gain + 1.f / 240);
        } else gain = std::max(0.f, gain - 1.f / 240);
        const float vg = gain * g_vol;
        o[i * 2] = (int16_t)std::max(-32768.f, std::min(32767.f, last[0] * vg)); o[i * 2 + 1] = (int16_t)std::max(-32768.f, std::min(32767.f, last[1] * vg));
    }
    if (!g_sfx.empty()) {
        float dt = 1.f / (g_aRate > 0 ? g_aRate : 48000);
        for (int i = 0; i < frames; i++) {
            float m = 0;
            for (auto& v : g_sfx) {
                v.t += dt; if (v.t < 0 || v.t >= v.dur) continue;
                float k = v.t / v.dur, f = v.f0 + (v.f1 - v.f0) * k; v.ph += 6.2831853f * f * dt; if (v.ph > 6.2831853f) v.ph -= 6.2831853f;
                float env = std::min(1.f, v.t / 0.004f) * (1 - k) * (1 - k);
                m += (sinf(v.ph) + 0.25f * sinf(2 * v.ph)) * env * v.vol;
            }
            for (int ch = 0; ch < 2; ch++) { int x = o[i * 2 + ch] + (int)(m * 32767); o[i * 2 + ch] = (int16_t)std::max(-32768, std::min(32767, x)); }
        }
        g_sfx.erase(std::remove_if(g_sfx.begin(), g_sfx.end(), [](const Sfx& v) { return v.t >= v.dur; }), g_sfx.end());
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static std::mutex g_aOpenMx;
static void openAudio(uint32_t rate) {
    std::lock_guard<std::mutex> ol(g_aOpenMx); if ((int)rate == g_aRate && g_aStream) return;
    if (g_aStream) { AAudioStream_requestStop(g_aStream); AAudioStream_close(g_aStream); g_aStream = nullptr; }
    AAudioStreamBuilder* b; if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return;
    AAudioStreamBuilder_setSampleRate(b, rate); AAudioStreamBuilder_setChannelCount(b, 2);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16); AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(b, audioCb, nullptr);
    if (AAudioStreamBuilder_openStream(b, &g_aStream) == AAUDIO_OK) AAudioStream_requestStart(g_aStream); else g_aStream = nullptr;
    AAudioStreamBuilder_delete(b); g_aRate = rate; LOG("audio %u Hz", rate);
}
static void sfx(float f0, float f1, float dur, float vol, float delay = 0) {
    if (!g_aStream) openAudio(48000);
    std::lock_guard<std::mutex> l(g_aMx); if (g_sfx.size() < 12) g_sfx.push_back({f0, f1, dur, vol, -delay, 0});
}
static void audioPacket(const uint8_t* p, size_t n) {   // [u32 rate][int16 stereo...]
    if (n < 8) return; uint32_t rate; memcpy(&rate, p, 4); if (rate < 8000 || rate > 192000) return;
    if ((int)rate != g_aRate || !g_aStream) openAudio(rate);
    const int16_t* s = (const int16_t*)(p + 4); size_t cnt = (n - 4) / 2;
    std::lock_guard<std::mutex> l(g_aMx); size_t L = g_aRing.size();
    for (size_t i = 0; i < cnt; i++) { g_aRing[g_aW] = s[i]; g_aW = (g_aW + 1) % L; }
    size_t fill = (g_aW - g_aR + L) % L;
    if (fill > rate * 2 / 4) g_aR = (g_aW - (rate * 2 * 6 / 100) / 2 * 2 + L) % L;   // over 250 ms behind (a long stall): jump back to 60 ms
    if (!g_aStarted && fill >= rate * 2 * 6 / 100) g_aStarted = true;   // start (or restart after a gap) with 60 ms in hand
}

// ============================================================ microphone (headset voice -> PC)
// Asks Android for the microphone once, then sends 20 ms chunks of 48 kHz mono sound to the PC as ["MIC1"][int16...].
static JNIEnv* g_env = nullptr; static jobject g_act = nullptr;
static int micPreset();
static AAudioStream* g_mic = nullptr; static std::string g_micBuf = "MIC1"; static bool g_micAsked = false; static double g_micNext = 0;
static std::atomic<int> g_micState{0};   // 0 off, 1 waiting for permission, 2 live
static bool micAllowed() {
    if (!g_env) return false; jclass c = g_env->GetObjectClass(g_act); jmethodID m = g_env->GetMethodID(c, "checkSelfPermission", "(Ljava/lang/String;)I");
    jstring str = g_env->NewStringUTF("android.permission.RECORD_AUDIO"); bool ok = m && g_env->CallIntMethod(g_act, m, str) == 0;
    if (g_env->ExceptionCheck()) { g_env->ExceptionClear(); ok = false; } g_env->DeleteLocalRef(str); g_env->DeleteLocalRef(c); return ok;
}
static void openUrl(const std::string& u) {   // hands the address to the Quest browser
    if (!g_env) return; JNIEnv* e = g_env;
    jclass uc = e->FindClass("android/net/Uri"), ic = e->FindClass("android/content/Intent"), ac = e->GetObjectClass(g_act);
    jstring us = e->NewStringUTF(u.c_str()), act = e->NewStringUTF("android.intent.action.VIEW");
    jobject uri = e->CallStaticObjectMethod(uc, e->GetStaticMethodID(uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;"), us);
    jobject in = e->NewObject(ic, e->GetMethodID(ic, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V"), act, uri);
    e->CallVoidMethod(g_act, e->GetMethodID(ac, "startActivity", "(Landroid/content/Intent;)V"), in);
    if (e->ExceptionCheck()) e->ExceptionClear();
}
static void micAsk() {
    if (!g_env) return; jclass c = g_env->GetObjectClass(g_act); jmethodID m = g_env->GetMethodID(c, "requestPermissions", "([Ljava/lang/String;I)V");
    jclass sc = g_env->FindClass("java/lang/String"); jstring str = g_env->NewStringUTF("android.permission.RECORD_AUDIO"); jobjectArray arr = g_env->NewObjectArray(1, sc, str);
    if (m) g_env->CallVoidMethod(g_act, m, arr, 1);
    if (g_env->ExceptionCheck()) g_env->ExceptionClear();
    g_env->DeleteLocalRef(arr); g_env->DeleteLocalRef(str); g_env->DeleteLocalRef(sc); g_env->DeleteLocalRef(c); LOG("asked for microphone permission");
}
static aaudio_data_callback_result_t micCb(AAudioStream*, void*, void* data, int32_t frames) {
    g_micBuf.append((const char*)data, (size_t)frames * 2);
    if (g_micBuf.size() >= 4 + 960 * 2) { sendFrame('B', g_micBuf); g_micBuf.assign("MIC1"); }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void micTick(bool want, double now) {   // called every frame; does real work about once a second
    if (now < g_micNext) return; g_micNext = now + 1.0;
    if (!want) { if (g_mic) { AAudioStream_requestStop(g_mic); AAudioStream_close(g_mic); g_mic = nullptr; LOG("microphone off"); } g_micState = 0; return; }
    if (g_mic) return;
    if (!micAllowed()) { g_micState = 1; if (!g_micAsked) { g_micAsked = true; micAsk(); } return; }
    AAudioStreamBuilder* b; if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT); AAudioStreamBuilder_setSampleRate(b, 48000); AAudioStreamBuilder_setChannelCount(b, 1);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16); AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setInputPreset(b, micPreset());   // Clear: full-quality voice. Less echo: phone-style echo cancelling
    AAudioStreamBuilder_setDataCallback(b, micCb, nullptr);
    if (AAudioStreamBuilder_openStream(b, &g_mic) == AAUDIO_OK && AAudioStream_requestStart(g_mic) == AAUDIO_OK) { g_micState = 2; LOG("microphone live"); }
    else { if (g_mic) AAudioStream_close(g_mic); g_mic = nullptr; LOG("microphone failed to open"); }
    AAudioStreamBuilder_delete(b);
}

// ============================================================ video decode
static std::mutex g_cMx;   // codec + reader
static AMediaCodec* g_codec = nullptr; static AImageReader* g_reader = nullptr;
// A reader is never deleted while the frame on screen still belongs to it (that crashed the app on every game start):
// it is retired here and freed by the render thread once that frame is released.
static std::vector<AImageReader*> g_oldReaders;
static int g_vw = 0, g_vh = 0; static bool g_waitKey = true; static std::atomic<double> g_lastOut{0}, g_lastIn{0};
static std::mutex g_metaMx; static std::map<int64_t, std::vector<float>> g_meta;   // pts(us) -> render pose
static std::atomic<bool> g_vSbs{false};
static std::atomic<double> g_lastVideo{0};
static void destroyCodec() {
    if (g_codec) { AMediaCodec_stop(g_codec); AMediaCodec_delete(g_codec); g_codec = nullptr; }
    if (g_reader) { g_oldReaders.push_back(g_reader); g_reader = nullptr; }
}
static bool createCodec(int w, int h) {
    destroyCodec();
    if (AImageReader_newWithUsage(w, h, AIMAGE_FORMAT_PRIVATE, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 4, &g_reader) != AMEDIA_OK) { LOG("reader failed"); return false; }
    ANativeWindow* win = nullptr; AImageReader_getWindow(g_reader, &win);
    g_codec = AMediaCodec_createDecoderByType("video/avc"); if (!g_codec) { LOG("no decoder"); return false; }
    AMediaFormat* f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, w); AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, h);
    AMediaFormat_setInt32(f, "low-latency", 1);                          // Android 11+: output each frame as soon as it's decoded
    AMediaFormat_setInt32(f, "vendor.qti-ext-dec-low-latency.enable", 1); // Qualcomm (Quest) decoder: same, vendor key
    AMediaFormat_setInt32(f, "priority", 0);                              // real-time
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_OPERATING_RATE, 120);
    media_status_t st = AMediaCodec_configure(g_codec, f, win, nullptr, 0); AMediaFormat_delete(f);
    if (st != AMEDIA_OK || AMediaCodec_start(g_codec) != AMEDIA_OK) { LOG("codec start failed %d", st); destroyCodec(); return false; }
    g_vw = w; g_vh = h; g_waitKey = true; { std::lock_guard<std::mutex> m(g_metaMx); g_meta.clear(); } LOG("decoder %dx%d", w, h); return true;
}
static std::map<int64_t, double> g_decIn; static std::mutex g_decMx; static float g_decMs = 0, g_pingMs = 0; static std::atomic<int> g_lost{0}, g_fixed{0};
static void videoPacket(const uint8_t* p, size_t n) {   // [0x56][flags][u16 w][u16 h][u32 frame#][meta 60?][annex-b]
    if (n < 10) return;
    int flags = p[1], w = p[2] | (p[3] << 8), h = p[4] | (p[5] << 8); uint32_t num; memcpy(&num, p + 6, 4);
    bool key = flags & 1, meta = flags & 4; g_vSbs = (flags & 2) != 0;
    size_t off = meta ? 70 : 10; if (n <= off) return;
    std::lock_guard<std::mutex> l(g_cMx);
    // A new game (or the desktop) numbers its frames from 0 again. Forget the old stream completely: its head poses would
    // otherwise crowd out the new ones and the game would show as a flat window instead of all around you.
    static uint32_t lastNum = 0; bool restarted = num + 100 < lastNum; lastNum = num;
    if (restarted) { std::lock_guard<std::mutex> m(g_metaMx); g_meta.clear(); LOG("new video stream"); }
    // A decoder that has been fed for a while without giving a single picture back is stuck (seen after a game's map load or an
    // encoder restart). Start a fresh one on the next keyframe instead of freezing until the app is reopened.
    bool stuck = g_codec && key && g_lastIn - g_lastOut > 0.6 && nowSec() - g_lastOut > 0.6;
    if (stuck) LOG("decoder gave no picture for %.1f s - starting a new one", nowSec() - g_lastOut.load());
    if (restarted || stuck || w != g_vw || h != g_vh || !g_codec) { if (!createCodec(w, h)) return; g_lastOut = nowSec(); }
    if (g_waitKey && !key) return;
    ssize_t idx = AMediaCodec_dequeueInputBuffer(g_codec, 3000);
    if (idx < 0) {
        if (idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) { LOG("decoder error %zd - starting a new one", idx); destroyCodec(); }   // broken decoder: rebuilt on the next frame
        g_waitKey = true; sendJson("{\"type\":\"needkey\"}"); return; }   // decoder is behind: skip to next keyframe
    g_waitKey = false;
    size_t cap; uint8_t* buf = AMediaCodec_getInputBuffer(g_codec, idx, &cap);
    size_t len = n - off; if (len > cap) len = cap; memcpy(buf, p + off, len);
    int64_t pts = (int64_t)num * 13889;
    if (meta) { std::lock_guard<std::mutex> m(g_metaMx); std::vector<float> v(15); memcpy(v.data(), p + 10, 60); g_meta[pts] = v; while (g_meta.size() > 40) g_meta.erase(g_meta.begin()); }
    { std::lock_guard<std::mutex> m(g_decMx); g_decIn[pts] = nowSec(); while (g_decIn.size() > 60) g_decIn.erase(g_decIn.begin()); }
    if (AMediaCodec_queueInputBuffer(g_codec, idx, 0, len, pts, 0) != AMEDIA_OK) { LOG("decoder rejected a frame - starting a new one"); destroyCodec(); g_waitKey = true; sendJson("{\"type\":\"needkey\"}"); return; }
    g_lastIn = nowSec(); g_lastVideo = nowSec();
}
// Video over UDP (see server.js): pieces of each frame are put back together here.
static std::atomic<int> g_udpPort{0}; static std::atomic<bool> g_udpOk{false}, g_poseUdp{false}; static int g_udpSock = -1; static sockaddr_in g_poseTo{};

static void udpVideoThread() {
    int s = socket(AF_INET, SOCK_DGRAM, 0); if (s < 0) return;
    int rb = 4 << 20; setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rb, sizeof rb);
    sockaddr_in a{}; a.sin_family = AF_INET; if (bind(s, (sockaddr*)&a, sizeof a) != 0) { close(s); return; }
    socklen_t al = sizeof a; getsockname(s, (sockaddr*)&a, &al); g_udpPort = ntohs(a.sin_port);
    timeval tv{0, 200000}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::vector<uint8_t> frame; std::vector<bool> have, parHave; std::vector<std::vector<uint8_t>> par; uint32_t cur = 0, flen = 0; size_t lastLen = 0; int got = 0, total = 0; double lastAsk = 0;
    uint8_t pk[2048];
    while (!g_quit) {
        sockaddr_in from{}; socklen_t fl2 = sizeof from; ssize_t n = recvfrom(s, pk, sizeof pk, 0, (sockaddr*)&from, &fl2); if (n < 8) continue;
        uint32_t seq; uint16_t idx, cnt; memcpy(&seq, pk, 4); memcpy(&idx, pk + 4, 2); memcpy(&cnt, pk + 6, 2);
        if (!seq) { if (!g_udpOk) { g_poseTo = from; g_udpSock = s; g_udpOk = true; sendJson("{\"type\":\"udpok\"}"); LOG("video over UDP"); } continue; }   // probe from the PC
        const bool isPar = (idx & 0x8000) != 0; const int pidx = idx & 0x7fff; const int FEC_G = 6;
        if (n < 9 || !cnt || cnt > 4000 || (!isPar && idx >= cnt) || (isPar && n < 13)) continue;
        if (seq != cur) {
            if ((int32_t)(seq - cur) < 0 && cur - seq < 1000) continue;   // late piece of an old frame
            if (total && got < total) {   // the previous frame could not be rebuilt: wait for a keyframe
                g_lost++; { std::lock_guard<std::mutex> l(g_cMx); g_waitKey = true; }
                if (nowSec() - lastAsk > 0.3) { lastAsk = nowSec(); sendJson("{\"type\":\"needkey\"}"); } }
            cur = seq; total = cnt; got = 0; flen = 0; lastLen = 0; frame.assign((size_t)cnt * 1400, 0); have.assign(cnt, false);
            int ng = (cnt + FEC_G - 1) / FEC_G; par.assign(ng, std::vector<uint8_t>()); parHave.assign(ng, false);
        }
        int grp;
        if (isPar) {
            if (pidx >= (int)par.size() || parHave[pidx]) continue;
            parHave[pidx] = true; par[pidx].assign(pk + 12, pk + n); memcpy(&flen, pk + 8, 4); grp = pidx;
        } else {
            if (have[idx]) continue; have[idx] = true; got++;
            size_t len = n - 8; memcpy(&frame[(size_t)idx * 1400], pk + 8, len); if (idx == cnt - 1) lastLen = len; grp = idx / FEC_G;
        }
        if (total && parHave[grp]) {   // exactly one piece of this group missing: rebuild it from the repair packet
            int lo = grp * FEC_G, hi = std::min((int)cnt, lo + FEC_G), miss = -1, nm = 0;
            for (int i = lo; i < hi; i++) if (!have[i]) { miss = i; nm++; }
            if (nm == 1) {
                std::vector<uint8_t> r(par[grp]); r.resize(1400, 0);
                for (int i = lo; i < hi; i++) if (i != miss) { const uint8_t* d = &frame[(size_t)i * 1400]; for (int k = 0; k < 1400; k++) r[k] ^= d[k]; }
                memcpy(&frame[(size_t)miss * 1400], r.data(), 1400); have[miss] = true; got++; g_fixed++;
            }
        }
        if (total && got == total) {
            size_t fl = (have[cnt - 1] && lastLen) ? (size_t)(cnt - 1) * 1400 + lastLen : flen;
            if (fl && fl <= frame.size()) { frame.resize(fl); videoPacket(frame.data(), frame.size()); }
            total = 0; }
    }
    close(s);
}
static void outputThread() {   // hand decoded frames to the image reader as soon as they're ready
    while (!g_quit) {
        bool did = false;
        { std::lock_guard<std::mutex> l(g_cMx);
          if (g_codec) { AMediaCodecBufferInfo info; ssize_t o = AMediaCodec_dequeueOutputBuffer(g_codec, &info, 2000);
            if (o >= 0) { AMediaCodec_releaseOutputBuffer(g_codec, o, true); did = true; g_lastOut = nowSec();
                std::lock_guard<std::mutex> m(g_decMx); auto it = g_decIn.find(info.presentationTimeUs);
                if (it != g_decIn.end()) { g_decMs = g_decMs * 0.9f + (float)(nowSec() - it->second) * 100.f; g_decIn.erase(g_decIn.begin(), ++it); } } } }
        if (!did) usleep(1000);
    }
}

// ============================================================ network
static double g_char[7] = {0, 100, 0, 0, 0, 0, 0};   // character settings, kept on the PC
static const char* CHAR_KEY[7] = {"height", "arm", "spread", "handUp", "handFwd", "tilt", "smooth"};
static void setFromPc(const std::string& k, int v);
static void handleJson(const std::string& s) {
    std::string type; if (!jStr(s, "type", type)) return;
    std::lock_guard<std::mutex> l(g_stMx);
    if (type == "poseok") { g_poseUdp = true; return; }
    if (type == "welcome" || type == "xr") {
        size_t at = type == "welcome" ? s.find("\"xr\":") : 0; if (at == std::string::npos) at = 0;
        if (type == "welcome") { double av = 0; jNum(s, "appv", av); jStr(s, "appurl", g_appUrl); g_newApp = av > APP_VERSION ? (int)av : 0; }
        std::string pc; if (type == "welcome" && jStr(s, "pc", pc) && !pc.empty()) g_pcName = pc;
        std::string sub = s.substr(at); bool a = false; jBool(sub, "active", a); g_gameActive = a; if (!a) g_peek = false; jStr(sub, "app", g_app);
        g_uiDirty = 1;
    } else if (type == "vstat") {
        std::string v; if (jStr(s, "headline", v)) g_verdict = v; jStr(s, "preset", g_preset);
        double d; if (jNum(s, "mbps", d)) g_mbps = d; if (jNum(s, "encFps", d)) g_fps = d;
        std::string src; if (jStr(s, "source", src)) g_app = src;
        g_uiDirty = 1;
    } else if (type == "set") {   // from the PC dashboard
        std::string k; double v = 0; jStr(s, "key", k); jNum(s, "v", v); int iv = (int)v;
        setFromPc(k, iv); g_uiDirty = 1;
    } else if (type == "loading") {
        std::string n; double st = 0; jStr(s, "name", n); jNum(s, "stage", st);
        if (n != g_loadName) g_loadSince = nowSec(); g_loadName = n; g_loadStage = (int)st;   // g_stMx is already held by handleJson (locking it again froze the app on every game start)
        g_uiDirty = 1;
    } else if (type == "pong") {
        double t; if (jNum(s, "t", t)) g_pingMs = (float)((nowSec() - t) * 1000);
    } else if (type == "character") {
        for (int i = 0; i < 7; i++) jNum(s, CHAR_KEY[i], g_char[i]);
        g_uiDirty = 1;
    } else if (type == "haptic") {
        std::string hand; double amp = 0, ms = 0; jStr(s, "hand", hand); jNum(s, "amp", amp); jNum(s, "ms", ms);
        g_haps.push_back({hand == "right" ? 1 : 0, (float)amp, (float)ms});
    } else if (type == "mods") {
        g_mods.clear(); jStr(s, "msg", g_modMsg); if (g_modMsg.empty()) jStr(s, "error", g_modMsg);
        size_t i = s.find("\"items\":[");
        while (i != std::string::npos) {   // items are flat and the PC strips braces from their text
            size_t ob = s.find('{', i); if (ob == std::string::npos) break; size_t cb = s.find('}', ob); if (cb == std::string::npos) break;
            std::string o = s.substr(ob, cb - ob + 1); Mod m; m.on = false;
            if (jStr(o, "g", m.game) && jStr(o, "id", m.id)) { jStr(o, "gn", m.gameName); jStr(o, "k", m.kind); jStr(o, "n", m.name); jStr(o, "d", m.desc); jBool(o, "on", m.on); g_mods.push_back(m); }
            i = cb + 1; if (i < s.size() && s[i] == ']') break;
        }
        g_uiDirty = 1;
    } else if (type == "modmsg") {
        jStr(s, "msg", g_modMsg); g_uiDirty = 1;
    } else if (type == "games") {
        g_games.clear(); size_t i = s.find("\"games\":[");
        while (i != std::string::npos) {
            size_t ob = s.find('{', i); if (ob == std::string::npos) break; size_t cb = s.find('}', ob); if (cb == std::string::npos) break;
            std::string o = s.substr(ob, cb - ob + 1); Game g; if (jStr(o, "id", g.id) && jStr(o, "name", g.name)) g_games.push_back(g);
            i = cb + 1; if (i < s.size() && s[i] == ']') break;
        }
        for (auto& g : g_games) if (!g_artAsked[g.id]) { g_artAsked[g.id] = true; sendJson("{\"type\":\"art\",\"id\":\"" + jEsc(g.id) + "\"}"); }
        g_uiDirty = 1;
    }
}
static bool discover(std::string& ip, std::string& name) {
    int s = socket(AF_INET, SOCK_DGRAM, 0); if (s < 0) return false;
    int on = 1; setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);
    timeval tv{0, 400000}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(9946); to.sin_addr.s_addr = INADDR_BROADCAST;
    bool ok = false;
    for (int t = 0; t < 6 && !ok && !g_quit; t++) {
        sendto(s, "ARCLINK?", 8, 0, (sockaddr*)&to, sizeof to);
        char b[512]; sockaddr_in from{}; socklen_t fl = sizeof from; ssize_t n = recvfrom(s, b, sizeof b - 1, 0, (sockaddr*)&from, &fl);
        if (n > 8 && !memcmp(b, "ARCLINK ", 8)) {
            b[n] = 0; char* nm = strchr(b + 8, ' '); name = nm ? nm + 1 : "your PC";
            char a[64]; inet_ntop(AF_INET, &from.sin_addr, a, sizeof a); ip = a; ok = true;
        }
    }
    close(s); return ok;
}
static int connectTo(const std::string& ip, int timeoutMs = 2500) {
    int s = socket(AF_INET, SOCK_STREAM, 0); if (s < 0) return -1;
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(9949); inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
    fcntl(s, F_SETFL, O_NONBLOCK);
    connect(s, (sockaddr*)&a, sizeof a);
    pollfd pf{s, POLLOUT, 0}; int err = 1; socklen_t el = sizeof err;
    if (poll(&pf, 1, timeoutMs) != 1 || getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) || err) { close(s); return -1; }
    fcntl(s, F_SETFL, 0);
    int on = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    int rb = 4 << 20; setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rb, sizeof rb);
    timeval tv{1, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    timeval stv{0, 50000}; setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof stv);   // a Wi-Fi hiccup must never freeze the headset view
    return s;
}
static void setStatus(const std::string& s) { std::lock_guard<std::mutex> l(g_stMx); g_status = s; g_uiDirty = 1; }
static void netThread() {
    std::string lastIp; { FILE* f = fopen((g_dataDir + "/last_pc.txt").c_str(), "r"); if (f) { char b[64] = {0}; if (fgets(b, sizeof b, f)) lastIp = b; fclose(f); while (!lastIp.empty() && lastIp.back() < ' ') lastIp.pop_back(); } }
    std::vector<uint8_t> buf; buf.reserve(1 << 20);
    while (!g_quit) {
        std::string ip, name; int s = -1;
        // Fast path: go straight to the PC we used last time (no waiting for Wi-Fi discovery).
        if (!lastIp.empty()) { setStatus("Connecting to your PC..."); s = connectTo(lastIp, 700); if (s >= 0) { ip = lastIp; name = "your PC"; } }
        if (s < 0) {
            setStatus("Looking for your PC on Wi-Fi...");
            if (!discover(ip, name)) { setStatus("No PC found. Start ArcLink on your PC (same Wi-Fi)."); sleep(1); continue; }
            setStatus("Connecting to " + name + "...");
            s = connectTo(ip);
            if (s < 0) { setStatus("Can't reach " + name + " (" + ip + "). Is ArcLink running?"); sleep(2); continue; }
        }
        { FILE* f = fopen((g_dataDir + "/last_pc.txt").c_str(), "w"); if (f) { fputs(ip.c_str(), f); fclose(f); } lastIp = ip; }
        { std::lock_guard<std::mutex> l(g_sendMx); g_sock = s; }
        { std::lock_guard<std::mutex> l(g_stMx); g_pcName = name; g_pcIp = ip; g_status = "Connected to " + name; g_uiDirty = 1; }
        g_connected = true; g_peek = false; LOG("connected to %s", ip.c_str());
        sendJson("{\"type\":\"hello\",\"role\":\"client\",\"name\":\"Quest (ArcLink app)\",\"device\":\"vr\",\"ua\":\"ArcLink native\",\"caps\":{\"H264\":\"hw\"},\"udp\":" + std::to_string(g_udpPort.load()) + "}"); sendCrashLog();
        sendJson(g_want90 ? "{\"type\":\"hz\",\"hz\":90}" : "{\"type\":\"hz\",\"hz\":72}");
        sendJson("{\"type\":\"wantvideo\",\"on\":true}");
        sendJson("{\"type\":\"games\"}");
        g_udpOk = false; g_poseUdp = false; { std::lock_guard<std::mutex> l(g_cMx); g_waitKey = true; }
        buf.clear(); double lastRx = nowSec();
        uint8_t tmp[65536];
        while (!g_quit) {
            ssize_t n = recv(s, tmp, sizeof tmp, 0);
            if (n == 0) break;
            if (n < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) { if (nowSec() - lastRx > 6) break; continue; } break; }
            lastRx = nowSec(); buf.insert(buf.end(), tmp, tmp + n);
            size_t at = 0;
            while (buf.size() - at >= 5) {
                uint32_t len; memcpy(&len, &buf[at], 4); if (len > (16u << 20)) { at = buf.size(); break; }
                if (buf.size() - at < 4 + len) break;
                char kind = buf[at + 4]; const uint8_t* body = &buf[at + 5]; size_t bl = len - 1;
                if (kind == 'J') handleJson(std::string((const char*)body, bl));
                else if (kind == 'B' && bl) { if (body[0] == 0x56) videoPacket(body, bl); else if (body[0] == 0x41) audioPacket(body + 1, bl - 1); else if (body[0] == 0x49) artPacket(body, bl); }
                at += 4 + len;
            }
            if (at) buf.erase(buf.begin(), buf.begin() + at);
        }
        { std::lock_guard<std::mutex> l(g_sendMx); close(g_sock); g_sock = -1; }
        g_connected = false; LOG("disconnected");
        setStatus("Lost the connection. Reconnecting...");
        sleep(1);
    }
}

// ============================================================ settings (saved on the headset)
struct Settings { int theme = 0, sharpen = 2, screen = 1, hud = 0, clicks = 3, upscale = 1, mic = 1, height = 0, arm = 1, saver = 1, rumble = 2, lead = 2, micClean = 1, vol = 3, steady = 2, smooth90 = 0; };
static const float STEADY_M[4] = {0.f, 0.02f, 0.045f, 0.09f}, VOL_GAIN[5] = {0.f, 0.35f, 0.65f, 1.f, 1.5f};   // metres of hand shake ignored while clicking   // saver: 0 off, 1 on, 2 max   // height in cm
static Settings g_set;
static void loadSettings() { FILE* f = fopen((g_dataDir + "/settings.txt").c_str(), "r"); if (!f) return; if (fscanf(f, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &g_set.theme, &g_set.sharpen, &g_set.screen, &g_set.hud, &g_set.clicks, &g_set.upscale, &g_set.mic, &g_set.height, &g_set.arm, &g_set.saver, &g_set.rumble, &g_set.lead, &g_set.micClean, &g_set.vol, &g_set.steady, &g_set.smooth90) < 5) g_set = Settings(); fclose(f);
    g_set.vol = std::max(0, std::min(4, g_set.vol)); g_set.steady = std::max(0, std::min(3, g_set.steady)); g_vol = VOL_GAIN[g_set.vol]; g_want90 = g_set.smooth90 != 0;
    g_set.height = std::max(-100, std::min(100, g_set.height)); g_set.saver = std::max(0, std::min(2, g_set.saver)); g_set.rumble = std::max(0, std::min(3, g_set.rumble)); g_set.lead = std::max(0, std::min(3, g_set.lead)); g_set.arm = std::max(0, std::min(3, g_set.arm));
    g_set.upscale = std::max(0, std::min(3, g_set.upscale));
    g_set.theme = std::max(0, std::min(3, g_set.theme)); g_set.sharpen = std::max(0, std::min(2, g_set.sharpen)); g_set.screen = std::max(0, std::min(2, g_set.screen)); }
static void saveSettings() { FILE* f = fopen((g_dataDir + "/settings.txt").c_str(), "w"); if (!f) return; fprintf(f, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", g_set.theme, g_set.sharpen, g_set.screen, g_set.hud, g_set.clicks, g_set.upscale, g_set.mic, g_set.height, g_set.arm, g_set.saver, g_set.rumble, g_set.lead, g_set.micClean, g_set.vol, g_set.steady, g_set.smooth90); fclose(f); }
static void applyHz();
static void setFromPc(const std::string& k, int v) { if (k == "up") g_set.upscale = std::max(0, std::min(3, v)); else if (k == "hud") g_set.hud = v ? 1 : 0; saveSettings(); }
static int micPreset() { return g_set.micClean ? AAUDIO_INPUT_PRESET_VOICE_PERFORMANCE : AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION; }
struct Theme { const char* name; float sky[3], horizon[3], floor[3], accent[3]; uint32_t ui; };
static const Theme THEMES[4] = {
    {"Mono",   {0.00f, 0.00f, 0.00f}, {0.10f, 0.10f, 0.10f}, {0.00f, 0.00f, 0.00f}, {0.85f, 0.85f, 0.85f}, 0xFF4A4A4A},
    {"Sunset", {0.05f, 0.02f, 0.10f}, {0.80f, 0.30f, 0.12f}, {0.03f, 0.01f, 0.02f}, {1.0f, 0.55f, 0.25f}, 0xFF3F8CFF},
    {"Ocean",  {0.00f, 0.03f, 0.08f}, {0.02f, 0.30f, 0.40f}, {0.00f, 0.02f, 0.03f}, {0.16f, 0.89f, 0.76f}, 0xFFC2E329},
    {"Void",   {0.00f, 0.00f, 0.00f}, {0.04f, 0.04f, 0.05f}, {0.00f, 0.00f, 0.00f}, {0.85f, 0.85f, 0.90f}, 0xFFE6DADA},
};
static uint32_t accentUI() { return THEMES[g_set.theme].ui; }
static const int LEAD_MS[4] = {0, 25, 45, 65};   // how far ahead the headset predicts your hands, to hide the trip to the PC
static const float SCREEN_W[3] = {2.4f, 3.2f, 4.4f};

// ============================================================ cover art (decoded on the headset with AImageDecoder)
struct Art { int w = 0, h = 0; std::vector<uint32_t> px; };
static std::map<std::string, Art> g_art;
static const int ART_W = 276, ART_H = 129;
static void artPacket(const uint8_t* p, size_t n) {   // [0x49][len][id][image]
    if (n < 3) return; int il = p[1]; if (n < 2 + (size_t)il + 16) return;
    std::string id((const char*)p + 2, il);
    AImageDecoder* d = nullptr; if (AImageDecoder_createFromBuffer(p + 2 + il, n - 2 - il, &d) != ANDROID_IMAGE_DECODER_SUCCESS) return;
    AImageDecoder_setAndroidBitmapFormat(d, ANDROID_BITMAP_FORMAT_RGBA_8888);
    AImageDecoder_setTargetSize(d, ART_W, ART_H);
    Art a; a.w = ART_W; a.h = ART_H; a.px.resize(ART_W * ART_H);
    size_t stride = AImageDecoder_getMinimumStride(d);
    std::vector<uint8_t> tmp(stride * ART_H);
    bool ok = AImageDecoder_decodeImage(d, tmp.data(), stride, tmp.size()) == ANDROID_IMAGE_DECODER_SUCCESS;
    if (ok) for (int y = 0; y < ART_H; y++) memcpy(&a.px[y * ART_W], &tmp[y * stride], ART_W * 4);
    AImageDecoder_delete(d);
    if (!ok) return;
    std::lock_guard<std::mutex> l(g_stMx); g_art[id] = std::move(a); g_uiDirty = 1;
}

// ============================================================ UI canvas (menu + loading panel), drawn on the CPU
struct Canvas { int w, h; std::vector<uint32_t> px; };
static uint32_t rgba(int r, int g, int b, int a = 255) { return (uint32_t)r | (g << 8) | (b << 16) | ((uint32_t)a << 24); }
static uint32_t withA(uint32_t c, int a) { return (c & 0xFFFFFF) | ((uint32_t)a << 24); }
static void blend(uint32_t& d, uint32_t c, float a) {
    int r = d & 255, g = (d >> 8) & 255, b = (d >> 16) & 255, da = d >> 24;
    int cr = c & 255, cg = (c >> 8) & 255, cb = (c >> 16) & 255, ca = (int)((c >> 24) * a);
    float t = ca / 255.f; int na = (int)(ca + da * (1 - t));
    if (da == 0) { d = rgba(cr, cg, cb, ca); return; }
    d = rgba(r + (cr - r) * t, g + (cg - g) * t, b + (cb - b) * t, std::min(255, na));
}
static float rrCover(int i, int j, int x, int y, int w, int h, int rad) {
    float dx = 0, dy = 0;
    if (i < x + rad) dx = x + rad - i - 0.5f; else if (i >= x + w - rad) dx = i - (x + w - rad) + 0.5f;
    if (j < y + rad) dy = y + rad - j - 0.5f; else if (j >= y + h - rad) dy = j - (y + h - rad) + 0.5f;
    return rad > 0 ? std::min(1.f, std::max(0.f, rad - sqrtf(dx * dx + dy * dy) + 0.5f)) : 1.f;
}
static void fillRR(Canvas& c, int x, int y, int w, int h, int rad, uint32_t col) {
    for (int j = std::max(0, y); j < std::min(c.h, y + h); j++) for (int i = std::max(0, x); i < std::min(c.w, x + w); i++) {
        float a = rrCover(i, j, x, y, w, h, rad); if (a > 0) blend(c.px[j * c.w + i], col, a);
    }
}
static void gradRR(Canvas& c, int x, int y, int w, int h, int rad, uint32_t top, uint32_t bot) {   // vertical gradient card
    for (int j = std::max(0, y); j < std::min(c.h, y + h); j++) {
        float t = (float)(j - y) / std::max(1, h - 1);
        uint32_t col = rgba((top & 255) * (1 - t) + (bot & 255) * t, ((top >> 8) & 255) * (1 - t) + ((bot >> 8) & 255) * t,
                            ((top >> 16) & 255) * (1 - t) + ((bot >> 16) & 255) * t, (top >> 24) * (1 - t) + (bot >> 24) * t);
        for (int i = std::max(0, x); i < std::min(c.w, x + w); i++) { float a = rrCover(i, j, x, y, w, h, rad); if (a > 0) blend(c.px[j * c.w + i], col, a); }
    }
}
static void strokeRR(Canvas& c, int x, int y, int w, int h, int rad, int th, uint32_t col) {
    for (int j = std::max(0, y); j < std::min(c.h, y + h); j++) for (int i = std::max(0, x); i < std::min(c.w, x + w); i++) {
        float o = rrCover(i, j, x, y, w, h, rad), in = rrCover(i, j, x + th, y + th, w - 2 * th, h - 2 * th, std::max(0, rad - th));
        if (i < x + th || i >= x + w - th || j < y + th || j >= y + h - th) in = 0;
        float a = o - in; if (a > 0) blend(c.px[j * c.w + i], col, a);
    }
}
static void blitArt(Canvas& c, const Art& a, int x, int y, int rad) {
    for (int j = 0; j < a.h; j++) for (int i = 0; i < a.w; i++) {
        int px = x + i, py = y + j; if (px < 0 || py < 0 || px >= c.w || py >= c.h) continue;
        float cov = rrCover(px, py, x, y, a.w, a.h, rad); if (cov > 0) blend(c.px[py * c.w + px], a.px[j * a.w + i] | 0xFF000000, cov);
    }
}
static int textW(const std::string& s, float sc) { int w = 0; for (char ch : s) { int k = (unsigned char)ch - 32; if (k < 0 || k >= 95) k = '?' - 32; w += FONT_ADV[k]; } return (int)(w * sc); }
static void text(Canvas& c, int x, int y, const std::string& s, uint32_t col, float sc = 1.f) {
    float cx = x;
    for (char ch : s) {
        int k = (unsigned char)ch - 32; if (k < 0 || k >= 95) k = '?' - 32;
        int gw = (int)(FONT_W * sc), gh = (int)(FONT_H * sc);
        for (int j = 0; j < gh; j++) for (int i = 0; i < gw; i++) {
            int px = (int)cx + i, py = y + j; if (px < 0 || py < 0 || px >= c.w || py >= c.h) continue;
            // bilinear glyph sampling: smooth edges at any size
            float fx = i / sc - 0.5f, fy = j / sc - 0.5f; int x0 = (int)floorf(fx), y0 = (int)floorf(fy); float ax = fx - x0, ay = fy - y0;
            auto G = [&](int gx, int gy) { return (gx < 0 || gy < 0 || gx >= FONT_W || gy >= FONT_H) ? 0.f : FONT[k][gy * FONT_W + gx] / 255.f; };
            float a = (G(x0, y0) * (1 - ax) + G(x0 + 1, y0) * ax) * (1 - ay) + (G(x0, y0 + 1) * (1 - ax) + G(x0 + 1, y0 + 1) * ax) * ay;
            if (a > 0.02f) blend(c.px[py * c.w + px], col, a);
        }
        cx += FONT_ADV[k] * sc;
    }
}
static void textC(Canvas& c, int cx, int y, const std::string& s, uint32_t col, float sc = 1.f) { text(c, cx - textW(s, sc) / 2, y, s, col, sc); }
static std::string clip(const std::string& s, int maxW, float sc) { std::string r = s; while (r.size() > 3 && textW(r + "...", sc) > maxW) r.pop_back(); return r == s ? s : r + "..."; }

struct Button { int x, y, w, h; std::string id; };
static std::vector<Button> g_buttons; static std::string g_hover;
static int g_tab = 0, g_gamePage = 0;
static const char* PRESETS[5][2] = {{"perf", "Smooth"}, {"bal", "Balanced"}, {"auto", "Auto"}, {"qual", "Sharp text"}, {"ultra", "Ultra"}};
static const char* PRESET_INFO[5] = {"Most frames, fewest hiccups. Softer picture.", "Good for most Wi-Fi.", "Adjusts to your Wi-Fi by itself.",
    "Readable text, still smooth. Needs good Wi-Fi.", "Sharpest. Needs a strong PC and Wi-Fi 6. Can stutter."};
static const uint32_t WHITE = 0xFFFFFFFF, DIMT = 0xFFC8B4AA, SOFT = 0xFFDCD2C8, FAINT = 0xFF9C8C82;

static void btn(Canvas& c, int x, int y, int w, int h, const std::string& id, const std::string& label, bool on = false, uint32_t base = 0x33FFFFFF, float sc = 1.f) {
    bool hv = g_hover == id; int rad = std::min(24, h / 2);
    if (on) gradRR(c, x, y, w, h, rad, accentUI(), withA(accentUI(), 200));
    else fillRR(c, x, y, w, h, rad, hv ? 0x55FFFFFF : base);
    if (hv) strokeRR(c, x, y, w, h, rad, 3, accentUI());
    textC(c, x + w / 2, y + (h - (int)(FONT_H * sc)) / 2 + 2, label, WHITE, sc);
    g_buttons.push_back({x, y, w, h, id});
}
static void chips(Canvas& c, int x, int y, const char* label, const std::string& prefix, std::vector<std::string> names, int cur) {
    text(c, x, y + 14, label, SOFT, 0.95f);
    int cx = x + 250;
    for (size_t i = 0; i < names.size(); i++) { int w = std::max(110, textW(names[i], 0.9f) + 44); btn(c, cx, y, w, 60, prefix + std::to_string(i), names[i], (int)i == cur, 0x26FFFFFF, 0.9f); cx += w + 12; }
}
static void drawMenu(Canvas& c) {
    std::lock_guard<std::mutex> l(g_stMx);
    std::fill(c.px.begin(), c.px.end(), 0); g_buttons.clear();
    gradRR(c, 0, 0, c.w, c.h, 44, rgba(13, 13, 13, 240), rgba(13, 13, 13, 240));
    strokeRR(c, 0, 0, c.w, c.h, 44, 2, 0x30FFFFFF);
    fillRR(c, 16, 16, 272, c.h - 32, 32, 0x1AFFFFFF);                              // sidebar
    text(c, 44, 40, "ArcLink", WHITE, 1.45f);
    fillRR(c, 46, 96, 54, 6, 3, accentUI());
    const char* tabs[7] = {"Home", "Games", "Picture", "Body", "Settings", "Hands", "Store"};
    for (int i = 0; i < 7; i++) btn(c, 36, 130 + i * 80, 232, 66, "tab" + std::to_string(i), tabs[i], g_tab == i, 0x00FFFFFF);
    if (g_newApp) btn(c, 160, 36, 112, 52, "upd", "Update", true, 0x40FFFFFF, 0.7f);
    fillRR(c, 44, c.h - 92, 18, 18, 9, g_connected ? rgba(41, 227, 140) : rgba(240, 80, 80));
    text(c, 72, c.h - 104, clip(g_connected ? g_pcName : "Offline", 200, 0.85f), SOFT, 0.85f);
    int X = 320, R = c.w - 40, W = R - X;
    if (g_tab == 0) {
        gradRR(c, X, 36, W, 250, 32, rgba(26, 26, 26, 230), rgba(26, 26, 26, 230));   // now playing
        text(c, X + 32, 60, g_gameActive ? "NOW PLAYING" : "READY", 0xFFF0E6DC, 0.8f);
        text(c, X + 32, 96, clip(g_gameActive ? g_app : "No game running", W - 64, 1.5f), WHITE, 1.5f);
        std::string v = g_verdict.empty() ? (g_connected ? "Streaming from " + g_pcName : g_status) : g_verdict;
        text(c, X + 32, 162, clip(v, W - 64, 0.85f), 0xFFE6DCD2, 0.85f);
        int bw = (W - 64 - 40) / 3;
        btn(c, X + 32, 206, bw, 62, "resume", "Resume", false, 0x40FFFFFF);
        btn(c, X + 32 + bw + 20, 206, bw, 62, "recenter", "Recenter", false, 0x40FFFFFF);
        btn(c, X + 32 + 2 * (bw + 20), 206, bw, 62, "quit", g_gameActive ? "Quit game" : "Exit app", false, rgba(190, 50, 70, 200));
        if (g_gameActive) btn(c, R - 330, 52, 298, 54, "peek", g_peek ? "Back to game" : "See PC desktop", g_peek, 0x40FFFFFF, 0.8f);
        text(c, X, 318, "Picture quality", SOFT, 0.95f);
        int qw = (W - 4 * 12) / 5;
        for (int i = 0; i < 5; i++) btn(c, X + i * (qw + 12), 360, qw, 64, std::string("q:") + PRESETS[i][0], PRESETS[i][1], g_preset == PRESETS[i][0], 0x26FFFFFF, 0.8f);
        char a[48], b[48]; snprintf(a, sizeof a, "%.0f", g_fps); snprintf(b, sizeof b, "%.0f", g_mbps);   // live stat tiles
        const char* lab[3] = {"frames / s", "Mbps", "VR games"}; std::string val[3] = {a, b, std::to_string(g_games.size())};
        int tw = (W - 40) / 3;
        for (int i = 0; i < 3; i++) { fillRR(c, X + i * (tw + 20), 452, tw, 120, 26, 0x1EFFFFFF); text(c, X + i * (tw + 20) + 26, 464, val[i], WHITE, 1.6f); text(c, X + i * (tw + 20) + 26, 528, lab[i], DIMT, 0.8f); }
        text(c, X, c.h - 80, "Menu button: open / close.   Hold it for 1 second: recenter.", FAINT, 0.75f);
        text(c, X, c.h - 50, "Point with your right hand and pull the trigger.", FAINT, 0.75f);
    } else if (g_tab == 1) {
        text(c, X, 44, "Your VR games", WHITE, 1.3f);
        text(c, X, 100, g_games.empty() ? "No VR games found on your PC yet." : "Pick one to start it on your PC.", DIMT, 0.85f);
        const int cols = 3, rows = 3, per = cols * rows; int cw = (W - (cols - 1) * 20) / cols;
        int pages = std::max(1, (int)(g_games.size() + per - 1) / per); g_gamePage = std::min(g_gamePage, pages - 1);
        for (int k = 0; k < per; k++) {
            size_t gi = g_gamePage * per + k; if (gi >= g_games.size()) break;
            const Game& g = g_games[gi]; int x = X + (k % cols) * (cw + 20), y = 146 + (k / cols) * 182;
            std::string id = "g:" + g.id; bool hv = g_hover == id;
            fillRR(c, x, y, cw, 170, 22, hv ? 0x40FFFFFF : 0x1EFFFFFF);
            auto it = g_art.find(g.id);
            if (it != g_art.end()) blitArt(c, it->second, x + (cw - ART_W) / 2, y + 8, 16);
            else { gradRR(c, x + (cw - ART_W) / 2, y + 8, ART_W, ART_H, 16, rgba(38, 38, 38), rgba(38, 38, 38)); textC(c, x + cw / 2, y + 50, clip(g.name, ART_W - 20, 0.9f), WHITE, 0.9f); }
            textC(c, x + cw / 2, y + 138, clip(g.name, cw - 24, 0.75f), WHITE, 0.75f);
            if (hv) strokeRR(c, x, y, cw, 170, 22, 3, accentUI());
            g_buttons.push_back({x, y, cw, 170, id});
        }
        if (pages > 1) {
            btn(c, X, c.h - 92, 150, 60, "pg-", "< Prev"); btn(c, R - 150, c.h - 92, 150, 60, "pg+", "Next >");
            char p[32]; snprintf(p, sizeof p, "Page %d of %d", g_gamePage + 1, pages); textC(c, X + W / 2, c.h - 78, p, DIMT, 0.85f);
        }
    } else if (g_tab == 2) {
        text(c, X, 44, "Picture", WHITE, 1.3f);
        text(c, X, 126, "Quality", SOFT, 0.95f);
        int qw = (W - 250 - 4 * 10) / 5, sel = 2;
        for (int i = 0; i < 5; i++) { btn(c, X + 250 + i * (qw + 10), 112, qw, 60, std::string("q:") + PRESETS[i][0], PRESETS[i][1], g_preset == PRESETS[i][0], 0x26FFFFFF, 0.72f); if (g_preset == PRESETS[i][0]) sel = i; }
        text(c, X + 250, 186, PRESET_INFO[sel], DIMT, 0.75f);
        chips(c, X, 250, "Sharpening", "s:sharp:", {"Off", "Normal", "Max"}, g_set.sharpen);
        chips(c, X, 334, "Upscaling", "s:up:", {"Off", "Sharp", "Extra sharp", "Cartoon games"}, g_set.upscale);
        chips(c, X, 418, "Screen size", "s:screen:", {"Small", "Medium", "Huge"}, g_set.screen);
        chips(c, X, 502, "Stats overlay", "s:hud:", {"Off", "On"}, g_set.hud);
        chips(c, X, 586, "Volume", "s:vol:", {"Off", "Low", "Medium", "Normal", "Loud"}, g_set.vol);
        chips(c, X, 670, "Click steadiness", "s:steady:", {"Off", "Low", "Normal", "High"}, g_set.steady);
    } else if (g_tab == 3) {
        text(c, X, 44, "Body and position", WHITE, 1.3f);
        btn(c, X, 112, 380, 84, "recenter", "Recenter now", true, 0x26FFFFFF, 1.0f);
        text(c, X + 410, 118, "Look straight ahead, then press.", SOFT, 0.8f);
        text(c, X + 410, 156, "Or hold the menu button for 1 second.", DIMT, 0.75f);
        text(c, X, 252, "Height", SOFT, 0.95f);
        btn(c, X + 250, 236, 90, 60, "h-", "-", false, 0x26FFFFFF, 1.1f);
        char hv[32]; if (g_set.height == 0) snprintf(hv, sizeof hv, "Normal"); else snprintf(hv, sizeof hv, "%s%d cm", g_set.height > 0 ? "+" : "", g_set.height);
        textC(c, X + 250 + 90 + 90, 250, hv, WHITE, 0.95f);
        btn(c, X + 250 + 270, 236, 90, 60, "h+", "+", false, 0x26FFFFFF, 1.1f);
        btn(c, X + 250 + 380, 236, 140, 60, "h0", "Reset", false, 0x26FFFFFF, 0.85f);
        text(c, X + 250, 306, "Taller or shorter in games. 5 cm a press.", FAINT, 0.72f);
        chips(c, X, 372, "Arm reach", "s:arm:", {"Shorter", "Normal", "Longer", "Extra long"}, g_set.arm);
        text(c, X + 250, 442, "Longer makes your hands reach further in games.", FAINT, 0.72f);
        fillRR(c, X, 520, W, 190, 22, 0x14FFFFFF);
        text(c, X + 24, 540, "Desktop controls", SOFT, 0.85f);
        text(c, X + 24, 580, "Trigger: click.  Grip: right-click.  Right stick: scroll.", DIMT, 0.75f);
        text(c, X + 24, 614, "Left stick up / down: move the screen nearer or further.", DIMT, 0.75f);
        text(c, X + 24, 648, "The bar under the screen has a keyboard and handy keys.", DIMT, 0.75f);
    } else if (g_tab == 6 && g_storeGame.empty()) {   // store front: your games, as covers
        text(c, X, 44, "Store", WHITE, 1.3f);
        text(c, X, 100, clip(!g_modMsg.empty() ? g_modMsg : g_games.empty() ? "No VR games found on your PC yet." : "Pick a game to play it or add mods.", W, 0.85f), DIMT, 0.85f);
        const int cols = 3, per = 9; int cw = (W - (cols - 1) * 20) / cols;
        int pages = std::max(1, (int)(g_games.size() + per - 1) / per); g_modPage = std::min(g_modPage, pages - 1);
        for (int k = 0; k < per; k++) {
            size_t gi = g_modPage * per + k; if (gi >= g_games.size()) break;
            const Game& g = g_games[gi]; int x = X + (k % cols) * (cw + 20), y = 146 + (k / cols) * 182;
            std::string id = "sg:" + g.id; bool hv = g_hover == id; int n = 0; for (auto& m : g_mods) if (m.game == g.id) n++;
            fillRR(c, x, y, cw, 170, 22, hv ? 0x40FFFFFF : 0x1EFFFFFF);
            auto it = g_art.find(g.id);
            if (it != g_art.end()) blitArt(c, it->second, x + (cw - ART_W) / 2, y + 6, 16);
            else textC(c, x + cw / 2, y + 50, clip(g.name, cw - 24, 0.9f), WHITE, 0.9f);
            char cnt[32]; snprintf(cnt, sizeof cnt, n == 1 ? "%d mod" : "%d mods", n);
            textC(c, x + cw / 2, y + 138, clip(g.name, cw - 130, 0.72f) + (n ? std::string("  ") + cnt : ""), WHITE, 0.72f);
            if (hv) strokeRR(c, x, y, cw, 170, 22, 3, accentUI());
            g_buttons.push_back({x, y, cw, 170, id});
        }
        if (pages > 1) { btn(c, X, c.h - 92, 150, 60, "mp-", "< Prev"); btn(c, R - 150, c.h - 92, 150, 60, "mp+", "Next >"); }
    } else if (g_tab == 6) {   // one game: play it, add or remove mods
        std::string name; for (auto& g : g_games) if (g.id == g_storeGame) name = g.name;
        btn(c, X, 36, 130, 60, "sback", "< Back", false, 0x26FFFFFF, 0.85f);
        text(c, X + 150, 48, clip(name, W - 340, 1.2f), WHITE, 1.2f);
        btn(c, R - 170, 36, 170, 60, "g:" + g_storeGame, "Play", true, 0x40FFFFFF);
        std::vector<size_t> list; for (size_t i = 0; i < g_mods.size(); i++) if (g_mods[i].game == g_storeGame) list.push_back(i);
        text(c, X, 110, clip(!g_modMsg.empty() ? g_modMsg : list.empty() ? "No mods for this game in the catalog yet." : "Restart the game after adding a mod.", W, 0.8f), DIMT, 0.8f);
        const int per = 5; int pages = std::max(1, (int)(list.size() + per - 1) / per); g_modPage = std::min(g_modPage, pages - 1);
        for (int k = 0; k < per; k++) {
            size_t li = g_modPage * per + k; if (li >= list.size()) break;
            const Mod& m = g_mods[list[li]]; int y = 150 + k * 108;
            fillRR(c, X, y, W, 96, 22, 0x1EFFFFFF);
            text(c, X + 24, y + 10, clip(m.kind == "pack" ? m.name + " (mod pack)" : m.name, W - 240, 0.95f), WHITE, 0.95f);
            text(c, X + 24, y + 52, clip(m.desc, W - 240, 0.72f), DIMT, 0.72f);
            btn(c, R - 190, y + 18, 170, 60, "m:" + std::to_string(list[li]), m.on ? "Remove" : "Install", false, 0x40FFFFFF, 0.85f);
        }
        if (pages > 1) { btn(c, X, c.h - 92, 150, 60, "mp-", "< Prev"); btn(c, R - 150, c.h - 92, 150, 60, "mp+", "Next >"); }
    } else if (g_tab == 5) {
        text(c, X, 44, "Hands and character", WHITE, 1.3f);
        chips(c, X, 112, "Hand prediction", "s:lead:", {"Raw", "Low", "Normal", "High"}, g_set.lead);
        text(c, X + 250, 182, "Raw: no prediction or hand changes. Others hide the delay.", FAINT, 0.72f);
        const char* lab[7] = {"Height (cm)", "Arm length (%)", "Hands apart (cm)", "Hands up (cm)", "Hands forward (cm)", "Hand tilt (deg)", "Steadying (adds delay)"};
        for (int i = 0; i < 7; i++) { int y = 224 + i * 68; char v[24]; snprintf(v, sizeof v, "%.0f", g_char[i]);
            text(c, X, y + 14, lab[i], SOFT, 0.85f);
            btn(c, X + 330, y, 90, 58, std::string("c-") + CHAR_KEY[i], "-", false, 0x26FFFFFF, 1.1f);
            textC(c, X + 480, y + 14, v, WHITE, 0.95f);
            btn(c, X + 540, y, 90, 58, std::string("c+") + CHAR_KEY[i], "+", false, 0x26FFFFFF, 1.1f); }
        btn(c, X + 660, 224, 180, 58, "c0reset", "Reset all", false, 0x26FFFFFF, 0.85f);
    } else {
        text(c, X, 44, "Settings", WHITE, 1.3f);
        std::vector<std::string> th; for (auto& t : THEMES) th.push_back(t.name);
        chips(c, X, 112, "Theme", "s:theme:", th, g_set.theme);
        chips(c, X, 196, "Menu feedback", "s:clicks:", {"Off", "Vibrate", "Sound", "Both"}, g_set.clicks);
        chips(c, X, 280, "Game vibration", "s:rumble:", {"Off", "Soft", "Normal", "Strong"}, g_set.rumble);
        chips(c, X, 448, "Battery saver", "s:saver:", {"Off", "On", "Max"}, g_set.saver);
        text(c, X, 530, g_set.saver == 2 ? "Longest play. Softer picture, no sharpening." : g_set.saver == 1 ? "Headset chip runs cooler. Same picture." : "Full power. Battery drains fastest.", FAINT, 0.75f);
        chips(c, X, 364, g_micState == 1 ? "Mic (press Allow)" : g_micState == 2 ? "Microphone (live)" : "Microphone", "s:mic:", {"Off", "Send my voice to the PC"}, g_set.mic);
        chips(c, X, 576, "Mic sound", "s:micclean:", {"Less echo", "Clear"}, g_set.micClean);
        chips(c, X, 660, "Frame rate (next game)", "s:hz:", {"72 Hz", "90 Hz"}, g_set.smooth90);
        text(c, X, 730, "Games hear you by themselves while ArcLink runs.", FAINT, 0.75f);
        text(c, X, 764, "Settings are saved on the headset.", FAINT, 0.75f);
    }
}
// Loading screen: three steps with live progress, floating over the animated world.
static void drawStatus(Canvas& c, double t) {
    std::lock_guard<std::mutex> l(g_stMx);
    std::fill(c.px.begin(), c.px.end(), 0); g_buttons.clear();
    gradRR(c, 0, 0, c.w, c.h, 44, rgba(13, 13, 13, 215), rgba(13, 13, 13, 215));
    strokeRR(c, 0, 0, c.w, c.h, 44, 2, 0x30FFFFFF);
    if (!g_loadName.empty() && g_connected) {   // a game is starting: show which one, how far along, and how long it has taken
        double el = nowSec() - g_loadSince; if (el < 0) el = 0;
        textC(c, c.w / 2, 60, clip(g_loadName, c.w - 160, 2.0f), WHITE, 2.0f);
        textC(c, c.w / 2, 150, "is starting on your PC", DIMT, 0.95f);
        const char* ln[3] = {"Game starts", "Game connects", "First picture"};
        int sx = 140, sw = (c.w - 280) / 3, stg = g_loadStage < 0 ? 0 : g_loadStage > 2 ? 2 : g_loadStage;
        for (int i = 0; i < 3; i++) {
            int cx = sx + i * sw + sw / 2, cy = 250;
            if (i < 2) fillRR(c, cx + 34, cy + 22, sw - 68, 6, 3, i < stg ? accentUI() : 0x30FFFFFF);
            bool done = i < stg, cur = i == stg; float pulse = cur ? 0.6f + 0.4f * sinf((float)t * 5) : 1.f;
            fillRR(c, cx - 26, cy, 52, 52, 26, done ? accentUI() : cur ? withA(accentUI(), (int)(255 * pulse)) : 0x30FFFFFF);
            textC(c, cx, cy + 6, done ? "OK" : std::to_string(i + 1), WHITE, done ? 0.75f : 0.9f);
            textC(c, cx, cy + 70, ln[i], done || cur ? WHITE : DIMT, 0.8f);
        }
        fillRR(c, 140, 400, c.w - 280, 10, 5, 0x22FFFFFF);
        float ph = fmodf((float)t * 0.6f, 1.f); int bx = 140 + (int)((c.w - 280 - 200) * (0.5f - 0.5f * cosf(ph * 6.2832f)));
        fillRR(c, bx, 400, 200, 10, 5, accentUI());
        char sec[64]; snprintf(sec, sizeof sec, "%d s", (int)el);
        textC(c, c.w / 2, 440, sec, WHITE, 0.9f);
        const char* tips[3] = {"The first start after an update can take a minute.", "Hold the menu button to recenter.", "Games hear you by themselves while ArcLink runs."};
        textC(c, c.w / 2, 486, el > 60 ? "Still loading. Check the PC if nothing changes soon." : tips[((int)(el / 8)) % 3], DIMT, 0.8f);
        return;
    }
    textC(c, c.w / 2, 50, "ArcLink", WHITE, 2.0f);
    textC(c, c.w / 2, 140, "Your PC, in VR", DIMT, 0.95f);
    int step = !g_connected ? (g_status.rfind("Connecting", 0) == 0 ? 1 : 0) : 2;
    const char* names[3] = {"Find your PC", "Connect", "Receive the picture"};
    int sx = 140, sw = (c.w - 280) / 3;
    for (int i = 0; i < 3; i++) {
        int cx = sx + i * sw + sw / 2, cy = 250;
        if (i < 2) fillRR(c, cx + 34, cy + 22, sw - 68, 6, 3, i < step ? accentUI() : 0x30FFFFFF);
        bool done = i < step, cur = i == step;
        float pulse = cur ? 0.6f + 0.4f * sinf((float)t * 5) : 1.f;
        fillRR(c, cx - 26, cy, 52, 52, 26, done ? accentUI() : cur ? withA(accentUI(), (int)(255 * pulse)) : 0x30FFFFFF);
        textC(c, cx, cy + 6, done ? "OK" : std::to_string(i + 1), WHITE, done ? 0.75f : 0.9f);
        textC(c, cx, cy + 70, names[i], done || cur ? WHITE : DIMT, 0.8f);
    }
    fillRR(c, 140, 400, c.w - 280, 10, 5, 0x22FFFFFF);   // moving progress bar
    float ph = fmodf((float)t * 0.6f, 1.f); int bx = 140 + (int)((c.w - 280 - 200) * (0.5f - 0.5f * cosf(ph * 6.2832f)));
    fillRR(c, bx, 400, 200, 10, 5, accentUI());
    textC(c, c.w / 2, 440, clip(g_status, c.w - 120, 0.9f), WHITE, 0.9f);
    textC(c, c.w / 2, 486, step == 2 ? "Start a game on your PC, or open the menu to pick one." : "Your PC and Quest must be on the same Wi-Fi.", DIMT, 0.8f);
    textC(c, c.w / 2, c.h - 70, "Menu button: ArcLink menu.   Hold it: recenter.", FAINT, 0.75f);
}
static void drawHud(Canvas& c) {
    std::lock_guard<std::mutex> l(g_stMx); std::fill(c.px.begin(), c.px.end(), 0);
    fillRR(c, 0, 0, c.w, c.h, c.h / 2, rgba(0, 0, 0, 175));
    char s[200]; snprintf(s, sizeof s, "%.0f fps   %.0f Mbps   Wi-Fi %.0f ms   decode %.0f ms   lost %d  fixed %d   %s", g_fps, g_mbps, g_pingMs, g_decMs, g_lost.load(), g_fixed.load(), g_udpOk ? "UDP" : "TCP"); textC(c, c.w / 2, (c.h - FONT_H) / 2 + 2, s, WHITE, 0.9f);
}

static void drawToast(Canvas& c, const std::string& t) {
    std::fill(c.px.begin(), c.px.end(), 0);
    fillRR(c, 0, 0, c.w, c.h, c.h / 2, withA(accentUI(), 230));
    textC(c, c.w / 2, (c.h - FONT_H) / 2 + 2, t, WHITE, 0.95f);
}
static std::vector<Button> g_barButtons;
static const char* BAR[8][2] = {{"k:osk", "Keyboard"}, {"k:esc", "Esc"}, {"k:enter", "Enter"}, {"k:back", "Delete"}, {"k:alttab", "Switch app"}, {"k:win", "Start"}, {"k:voldown", "Vol -"}, {"k:volup", "Vol +"}};
static void drawBar(Canvas& c) {   // keys under the desktop screen
    std::fill(c.px.begin(), c.px.end(), 0); g_buttons.clear();
    fillRR(c, 0, 0, c.w, c.h, 30, rgba(13, 13, 13, 230));
    int bw = (c.w - 24 - 7 * 10) / 8;
    for (int i = 0; i < 8; i++) btn(c, 12 + i * (bw + 10), 12, bw, c.h - 24, BAR[i][0], BAR[i][1], false, 0x22FFFFFF, 0.8f);
    g_barButtons.swap(g_buttons); g_buttons.clear();
}

// ============================================================ GL
static const char* VS = R"(#version 300 es
layout(location=0) in vec2 pos; uniform mat4 mvp; uniform vec4 uvr; out vec2 uv;
void main(){ uv = uvr.xy + vec2(pos.x+0.5, 0.5-pos.y)*uvr.zw; gl_Position = mvp*vec4(pos,0.0,1.0); })";
static const char* FS_EXT = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float; uniform samplerExternalOES tex; uniform vec4 tint; uniform vec4 uvr; uniform vec2 px; uniform float sharp, mode; in vec2 uv; out vec4 o;
vec3 S(vec2 p){ return texture(tex, clamp(p, uvr.xy + px*0.5, uvr.xy + uvr.zw - px*0.5)).rgb; }
vec3 T(vec2 d){ return S(uv + d*px); }
vec3 bicubic(){   // Catmull-Rom in 5 taps: keeps edges crisp when the picture is stretched to the headset's screens
  vec2 sp = uv/px, tp = floor(sp - 0.5) + 0.5, f = sp - tp;
  vec2 w0 = f*(-0.5 + f*(1.0 - 0.5*f)), w1 = 1.0 + f*f*(-2.5 + 1.5*f), w2 = f*(0.5 + f*(2.0 - 1.5*f)), w3 = f*f*(-0.5 + 0.5*f);
  vec2 w12 = w1 + w2, t0 = (tp - 1.0)*px, t3 = (tp + 2.0)*px, t12 = (tp + w2/w12)*px;
  vec3 c = S(vec2(t12.x, t0.y))*w12.x*w0.y + S(vec2(t0.x, t12.y))*w0.x*w12.y + S(t12)*w12.x*w12.y + S(vec2(t3.x, t12.y))*w3.x*w12.y + S(vec2(t12.x, t3.y))*w12.x*w3.y;
  return c / (w12.x*w0.y + w0.x*w12.y + w12.x*w12.y + w3.x*w12.y + w12.x*w3.y); }
void main(){ vec3 e = mode > 0.5 ? bicubic() : texture(tex, uv).rgb;
  if (mode > 1.5) {   // flat-colour games: smooth out compression blocks in flat areas, keep real edges
    vec3 s = e; float k = 1.0;
    for (int i = 0; i < 4; i++) { vec2 d = vec2(i == 0 ? 1.0 : i == 1 ? -1.0 : 0.0, i == 2 ? 1.0 : i == 3 ? -1.0 : 0.0);
      vec3 n = T(d); float w = 1.0 - smoothstep(0.02, 0.08, dot(abs(n - e), vec3(0.333))); s += n*w; k += w; }
    e = s / k; }
  if (sharp > 0.0) {   // upscaler: contrast-adaptive sharpening (the RCAS step of FSR 1): strongest on soft edges, limited so it never rings or clips
    vec3 b = T(vec2(0.0,-1.0)), d = T(vec2(-1.0,0.0)), f = T(vec2(1.0,0.0)), h = T(vec2(0.0,1.0));
    vec3 mn = min(min(b,d),min(f,h)), mx = max(max(b,d),max(f,h));
    vec3 lo = max(-mn/(4.0*mx + 1e-4), (1.0-mx)/(4.0*mn - 4.0 - 1e-4));
    float lobe = max(-0.1875, min(max(lo.r, max(lo.g, lo.b)), 0.0))*sharp;
    e = clamp((lobe*(b+d+f+h) + e)/(4.0*lobe + 1.0), 0.0, 1.0); }
  o = vec4(pow(e, vec3(2.2))*tint.rgb, 1.0); })";   // video is sRGB; the eye buffer re-encodes it
static const char* FS_EXT_PLAIN = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float; uniform samplerExternalOES tex; uniform vec4 tint; in vec2 uv; out vec4 o;
void main(){ vec3 c = texture(tex, uv).rgb; o = vec4(pow(c, vec3(2.2))*tint.rgb, 1.0); })";
static const char* FS_2D = R"(#version 300 es
precision mediump float; uniform sampler2D tex; uniform vec4 tint; in vec2 uv; out vec4 o;
void main(){ vec4 c = texture(tex, uv); o = vec4(pow(c.rgb, vec3(2.2))*tint.rgb, c.a*tint.a); })";
static const char* VS_ENV = R"(#version 300 es
layout(location=0) in vec2 pos; out vec2 ndc; void main(){ ndc = pos*2.0; gl_Position = vec4(pos*2.0, 0.999, 1.0); })";
// Procedural world: sky gradient, twinkling stars, glowing floor grid and (while loading) a spinning ring.
static const char* FS_ENV = R"(#version 300 es
precision highp float; in vec2 ndc; out vec4 o;
uniform vec4 tans; uniform mat3 rot; uniform vec3 eye; uniform float t, ring, ringYaw; uniform vec3 sky, hor, flo, acc;
float hash(vec3 p){ return fract(sin(dot(p, vec3(12.9898,78.233,37.719)))*43758.5453); }
void main(){
  vec3 dv = vec3(mix(tans.x,tans.y,ndc.x*0.5+0.5), mix(tans.w,tans.z,ndc.y*0.5+0.5), -1.0);
  vec3 w = normalize(rot*dv); float h = w.y;
  vec3 c = mix(hor, sky, smoothstep(0.0, 0.55, h)) + hor*exp(-abs(h)*14.0)*0.5;
  if (h > 0.0) { vec3 sd = w*160.0; vec3 cl = floor(sd); float r = hash(cl);
    if (r > 0.982) { float d = length(fract(sd)-0.5); c += vec3(0.9,0.92,1.0)*smoothstep(0.18,0.0,d)*(0.55+0.45*sin(t*1.7+r*90.0)); }
    float az = atan(w.x, -w.z); float wave = h - 0.24 - 0.07*sin(az*3.0 + t*0.12) - 0.035*sin(az*7.0 - t*0.2);
    float rib = exp(-wave*wave*120.0) + 0.6*exp(-(wave-0.13)*(wave-0.13)*220.0);
    float rays = 0.65 + 0.35*sin(az*46.0 + sin(az*9.0 + t*0.3)*2.0);
    c += mix(acc, vec3(0.45,1.0,0.8), 0.35)*rib*rays*0.20; }
  else { float tt = max(eye.y,0.3) / -h; vec2 p = eye.xz + w.xz*tt; vec2 g = abs(fract(p*0.5)-0.5)*2.0;
    float line = smoothstep(0.94, 1.0, max(g.x,g.y)); float fade = exp(-tt*0.07);
    float pulse = 0.5+0.5*sin(length(p)*0.8 - t*1.5);
    c = mix(hor*0.6, flo + acc*line*(0.35+0.4*pulse), fade); }
  if (ring > 0.0) { vec3 rd = normalize(vec3(-sin(ringYaw), 0.42, -cos(ringYaw)));
    float a = acos(clamp(dot(w, rd), -1.0, 1.0)); float band = smoothstep(0.010, 0.0, abs(a-0.085));
    vec3 ux = normalize(cross(rd, vec3(0,1,0))), uy = cross(ux, rd); float ph = atan(dot(w,uy), dot(w,ux))/6.2832 + 0.5;
    float arc = smoothstep(0.0, 0.05, fract(ph - t*0.7)) * smoothstep(0.45, 0.3, fract(ph - t*0.7));
    c += acc*band*(0.25 + arc*1.6)*ring + acc*exp(-a*18.0)*0.08*ring; }
  c += (hash(vec3(gl_FragCoord.xy, fract(t))) - 0.5)/160.0;
  o = vec4(max(c, 0.0), 1.0);
})";
static GLuint compile(const char* vs, const char* fs) {
    auto sh = [](GLenum t, const char* s) { GLuint h = glCreateShader(t); glShaderSource(h, 1, &s, nullptr); glCompileShader(h); GLint ok; glGetShaderiv(h, GL_COMPILE_STATUS, &ok); if (!ok) { char b[1024]; glGetShaderInfoLog(h, 1024, nullptr, b); LOG("shader: %s", b); } return h; };
    GLuint p = glCreateProgram(); glAttachShader(p, sh(GL_VERTEX_SHADER, vs)); glAttachShader(p, sh(GL_FRAGMENT_SHADER, fs)); glLinkProgram(p); return p;
}
static GLuint g_barTex, g_progEnv, g_hudTex, g_progExt, g_prog2d, g_vbo, g_vao, g_vidTex, g_uiTex, g_whiteTex;
static EGLDisplay g_dpy; static EGLContext g_ctx; static EGLConfig g_cfg;
static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC p_getClientBuf; static PFNEGLCREATEIMAGEKHRPROC p_createImage; static PFNEGLDESTROYIMAGEKHRPROC p_destroyImage;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_imageTarget;
static AImage* g_curImg = nullptr; static EGLImageKHR g_curEgl = EGL_NO_IMAGE_KHR; static std::vector<float> g_curMeta; static bool g_haveFrame = false;

static void initGL() {
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY); eglInitialize(g_dpy, nullptr, nullptr);
    EGLint attr[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLint n; eglChooseConfig(g_dpy, attr, &g_cfg, 1, &n);
    EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE}; g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, ca);
    EGLint pa[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE}; EGLSurface pb = eglCreatePbufferSurface(g_dpy, g_cfg, pa);
    eglMakeCurrent(g_dpy, pb, pb, g_ctx);
    p_getClientBuf = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    p_createImage = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    p_destroyImage = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    p_imageTarget = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    g_progEnv = compile(VS_ENV, FS_ENV); g_progExt = compile(VS, FS_EXT);
    { GLint ok = 0; glGetProgramiv(g_progExt, GL_LINK_STATUS, &ok); if (!ok) { LOG("upscaler shader failed, using plain video shader"); g_progExt = compile(VS, FS_EXT_PLAIN); } } g_prog2d = compile(VS, FS_2D);
    float q[] = {-0.5f, -0.5f, 0.5f, -0.5f, -0.5f, 0.5f, 0.5f, 0.5f};
    glGenVertexArrays(1, &g_vao); glBindVertexArray(g_vao); glGenBuffers(1, &g_vbo); glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STATIC_DRAW); glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glGenTextures(1, &g_vidTex); glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_vidTex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenTextures(1, &g_uiTex); glBindTexture(GL_TEXTURE_2D, g_uiTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenTextures(1, &g_hudTex); glBindTexture(GL_TEXTURE_2D, g_hudTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenTextures(1, &g_barTex); glBindTexture(GL_TEXTURE_2D, g_barTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    uint32_t white = 0xffffffff; glGenTextures(1, &g_whiteTex); glBindTexture(GL_TEXTURE_2D, g_whiteTex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
}
static void latchVideo() {   // newest decoded frame -> external texture
    std::lock_guard<std::mutex> l(g_cMx);
    if (!g_oldReaders.empty()) {
        if (g_curEgl != EGL_NO_IMAGE_KHR) { p_destroyImage(g_dpy, g_curEgl); g_curEgl = EGL_NO_IMAGE_KHR; }
        if (g_curImg) { AImage_delete(g_curImg); g_curImg = nullptr; }
        g_haveFrame = false;
        for (auto* r : g_oldReaders) AImageReader_delete(r);
        g_oldReaders.clear();
    }
    if (!g_reader) return;
    AImage* img = nullptr; if (AImageReader_acquireLatestImage(g_reader, &img) != AMEDIA_OK || !img) return;
    AHardwareBuffer* hb = nullptr; AImage_getHardwareBuffer(img, &hb);
    EGLClientBuffer cb = hb && p_getClientBuf ? p_getClientBuf(hb) : nullptr;
    EGLint ia[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR ei = cb ? p_createImage(g_dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, ia) : EGL_NO_IMAGE_KHR;
    if (ei == EGL_NO_IMAGE_KHR) { AImage_delete(img); return; }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_vidTex); p_imageTarget(GL_TEXTURE_EXTERNAL_OES, ei);
    if (g_curEgl != EGL_NO_IMAGE_KHR) p_destroyImage(g_dpy, g_curEgl);
    if (g_curImg) AImage_delete(g_curImg);
    g_curImg = img; g_curEgl = ei; g_haveFrame = true;
    int64_t ts = 0; AImage_getTimestamp(img, &ts); int64_t pts = ts / 1000;
    std::lock_guard<std::mutex> m(g_metaMx); auto it = g_meta.lower_bound(pts - 2);
    if (it != g_meta.end() && llabs(it->first - pts) < 5) g_curMeta = it->second; else if (!g_vSbs) g_curMeta.clear();
}
static void drawQuad(GLuint prog, GLenum target, GLuint tex, const M4& mvp, float u0, float v0, float du, float dv, float r = 1, float g = 1, float b = 1, float a = 1) {
    glUseProgram(prog); glActiveTexture(GL_TEXTURE0); glBindTexture(target, tex);
    glUniform1i(glGetUniformLocation(prog, "tex"), 0);
    glUniformMatrix4fv(glGetUniformLocation(prog, "mvp"), 1, GL_FALSE, mvp.m);
    glUniform4f(glGetUniformLocation(prog, "uvr"), u0, v0, du, dv); glUniform4f(glGetUniformLocation(prog, "tint"), r, g, b, a);
    if (target == GL_TEXTURE_EXTERNAL_OES) { glUniform2f(glGetUniformLocation(prog, "px"), g_vw ? 1.f / g_vw : 0, g_vh ? 1.f / g_vh : 0); glUniform1f(glGetUniformLocation(prog, "sharp"), g_set.saver == 2 ? 0.f : g_set.upscale == 2 ? 1.0f : g_set.upscale == 3 ? 0.9f : g_set.upscale == 1 ? 0.6f : 0.f);
        glUniform1f(glGetUniformLocation(prog, "mode"), g_set.saver == 2 || !g_set.upscale ? 0.f : g_set.upscale == 3 ? 2.f : 1.f); }
    glBindVertexArray(g_vao); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// ============================================================ OpenXR
#define XRC(x) do { XrResult _r = (x); if (XR_FAILED(_r)) { LOG("%s failed: %d", #x, _r); } } while (0)
static PFN_xrRequestDisplayRefreshRateFB g_setRate = nullptr;
static XrInstance g_inst; static XrSystemId g_sys; static XrSession g_sess = XR_NULL_HANDLE; static XrSpace g_space, g_viewSpace, g_localSp = XR_NULL_HANDLE;
static void applyHz() { g_want90 = g_set.smooth90 != 0; if (g_setRate && g_sess) g_setRate(g_sess, g_set.smooth90 ? 90.f : 72.f); }
static bool g_running = false, g_focused = false;
struct Eye { XrSwapchain sc; int w, h; std::vector<XrSwapchainImageOpenGLESKHR> imgs; GLuint fbo, depth; };
static Eye g_eyes[2];
static PFN_xrPerfSettingsSetPerformanceLevelEXT g_perf = nullptr;
// The headset chip is the big battery drain after the screen: ask for lower clocks when the battery saver is on.
static void applyPower() {
    if (!g_perf) return;
    XrPerfSettingsLevelEXT cpu = g_set.saver == 2 ? XR_PERF_SETTINGS_LEVEL_POWER_SAVINGS_EXT : g_set.saver == 1 ? XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT : XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT;
    XrPerfSettingsLevelEXT gpu = g_set.saver ? XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT : XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT;
    g_perf(g_sess, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, cpu); g_perf(g_sess, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, gpu);
}
static XrActionSet g_aset; static XrAction aGrip, aAim, aTrig, aSqueeze, aStick, aStickClick, aA, aB, aMenu, aHaptic;
static XrPath hands[2]; static XrSpace gripSp[2], aimSp[2];

static XrAction mkAction(const char* name, XrActionType t) {
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO}; strcpy(ci.actionName, name); strcpy(ci.localizedActionName, name); ci.actionType = t;
    ci.countSubactionPaths = 2; ci.subactionPaths = hands; XrAction a; XRC(xrCreateAction(g_aset, &ci, &a)); return a;
}
static XrPath P(const char* s) { XrPath p; xrStringToPath(g_inst, s, &p); return p; }
static void initActions() {
    XrActionSetCreateInfo ai{XR_TYPE_ACTION_SET_CREATE_INFO}; strcpy(ai.actionSetName, "arclink"); strcpy(ai.localizedActionSetName, "ArcLink");
    XRC(xrCreateActionSet(g_inst, &ai, &g_aset));
    hands[0] = P("/user/hand/left"); hands[1] = P("/user/hand/right");
    aGrip = mkAction("grip", XR_ACTION_TYPE_POSE_INPUT); aAim = mkAction("aim", XR_ACTION_TYPE_POSE_INPUT);
    aTrig = mkAction("trigger", XR_ACTION_TYPE_FLOAT_INPUT); aSqueeze = mkAction("squeeze", XR_ACTION_TYPE_FLOAT_INPUT);
    aStick = mkAction("stick", XR_ACTION_TYPE_VECTOR2F_INPUT); aStickClick = mkAction("stickclick", XR_ACTION_TYPE_BOOLEAN_INPUT);
    aA = mkAction("btna", XR_ACTION_TYPE_BOOLEAN_INPUT); aB = mkAction("btnb", XR_ACTION_TYPE_BOOLEAN_INPUT);
    aMenu = mkAction("menu", XR_ACTION_TYPE_BOOLEAN_INPUT); aHaptic = mkAction("haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT);
    std::vector<XrActionSuggestedBinding> b;
    for (int h = 0; h < 2; h++) {
        std::string s = h ? "/user/hand/right" : "/user/hand/left";
        b.push_back({aGrip, P((s + "/input/grip/pose").c_str())}); b.push_back({aAim, P((s + "/input/aim/pose").c_str())});
        b.push_back({aTrig, P((s + "/input/trigger/value").c_str())}); b.push_back({aSqueeze, P((s + "/input/squeeze/value").c_str())});
        b.push_back({aStick, P((s + "/input/thumbstick").c_str())}); b.push_back({aStickClick, P((s + "/input/thumbstick/click").c_str())});
        b.push_back({aA, P((s + (h ? "/input/a/click" : "/input/x/click")).c_str())}); b.push_back({aB, P((s + (h ? "/input/b/click" : "/input/y/click")).c_str())});
        b.push_back({aHaptic, P((s + "/output/haptic").c_str())});
    }
    b.push_back({aMenu, P("/user/hand/left/input/menu/click")});   // the â˜° button (the right one belongs to Meta)
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING}; sb.interactionProfile = P("/interaction_profiles/oculus/touch_controller");
    sb.suggestedBindings = b.data(); sb.countSuggestedBindings = (uint32_t)b.size(); XRC(xrSuggestInteractionProfileBindings(g_inst, &sb));
}
static void initSessionObjects() {
    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo si{XR_TYPE_ACTION_SPACE_CREATE_INFO}; si.poseInActionSpace.orientation.w = 1; si.subactionPath = hands[h];
        si.action = aGrip; XRC(xrCreateActionSpace(g_sess, &si, &gripSp[h])); si.action = aAim; XRC(xrCreateActionSpace(g_sess, &si, &aimSp[h]));
    }
    XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO}; at.countActionSets = 1; at.actionSets = &g_aset; XRC(xrAttachSessionActionSets(g_sess, &at));
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO}; rs.poseInReferenceSpace.orientation.w = 1;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    if (XR_FAILED(xrCreateReferenceSpace(g_sess, &rs, &g_space))) { rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL; xrCreateReferenceSpace(g_sess, &rs, &g_space); }
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW; XRC(xrCreateReferenceSpace(g_sess, &rs, &g_viewSpace));
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL; xrCreateReferenceSpace(g_sess, &rs, &g_localSp);
    uint32_t nv = 0; XrViewConfigurationView vcv[2]{{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    XRC(xrEnumerateViewConfigurationViews(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &nv, vcv));
    uint32_t nf = 0; xrEnumerateSwapchainFormats(g_sess, 0, &nf, nullptr); std::vector<int64_t> fm(nf); xrEnumerateSwapchainFormats(g_sess, nf, &nf, fm.data());
    int64_t fmt = GL_SRGB8_ALPHA8; bool has = false; for (auto f : fm) if (f == GL_SRGB8_ALPHA8) has = true; if (!has && nf) fmt = fm[0];
    for (int e = 0; e < 2; e++) {
        Eye& E = g_eyes[e]; // draw finer than Quest's default so the upscaler has real panel pixels to fill
        E.w = std::min(vcv[e].maxImageRectWidth, vcv[e].recommendedImageRectWidth * 5 / 4) & ~7u; E.h = std::min(vcv[e].maxImageRectHeight, vcv[e].recommendedImageRectHeight * 5 / 4) & ~7u;
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO}; ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT; ci.format = fmt;
        ci.sampleCount = 1; ci.width = E.w; ci.height = E.h; ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
        XRC(xrCreateSwapchain(g_sess, &ci, &E.sc));
        uint32_t ni = 0; xrEnumerateSwapchainImages(E.sc, 0, &ni, nullptr); E.imgs.assign(ni, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
        xrEnumerateSwapchainImages(E.sc, ni, &ni, (XrSwapchainImageBaseHeader*)E.imgs.data());
        glGenFramebuffers(1, &E.fbo); glGenRenderbuffers(1, &E.depth); glBindRenderbuffer(GL_RENDERBUFFER, E.depth); glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, E.w, E.h);
        LOG("eye %d: %dx%d", e, E.w, E.h);
    }
    // The screen runs at the same rate the PC renders and encodes at, so frames line up.
    PFN_xrRequestDisplayRefreshRateFB setRate = nullptr; xrGetInstanceProcAddr(g_inst, "xrRequestDisplayRefreshRateFB", (PFN_xrVoidFunction*)&setRate);
    g_setRate = setRate; applyHz();
    xrGetInstanceProcAddr(g_inst, "xrPerfSettingsSetPerformanceLevelEXT", (PFN_xrVoidFunction*)&g_perf);
    applyPower();
}

// ============================================================ main loop state
static bool g_menuOpen = false; static V3 g_menuPos; static Q4 g_menuRot;
static V3 g_screenPos{0, 1.5f, -2.6f}; static Q4 g_screenRot{0, 0, 0, 1}; static bool g_screenPlaced = false;
static const float MENU_W = 1.7f, MENU_H = 1.7f * 800 / 1280;
static Canvas g_canvas{1280, 800, std::vector<uint32_t>(1280 * 800)};
static Canvas g_hud{560, 72, std::vector<uint32_t>(560 * 72)};
static float g_loadYaw = 0; static bool g_loadYawSet = false; static double g_lastPanelDraw = 0, g_lastHudDraw = 0, g_t0 = nowSec();
static bool g_hasLayerSettings = false;
static bool g_prevMenuBtn = false, g_prevTrig = false, g_prevB = false; static double g_bothSticksSince = 0;
static double g_lastMouse = 0; static int g_lastMouseB = -1;
static Canvas g_bar{1280, 112, std::vector<uint32_t>(1280 * 112)}; static int g_barDirty = 1;
static std::string g_toast; static double g_toastUntil = 0; static bool g_toastDirty = false;
static void toast(const std::string& t) { g_toast = t; g_toastUntil = nowSec() + 1.8; g_toastDirty = true; }
// Recenter: everything sent to the game is turned and moved so that "forward" and "the middle of the room" are where you
// were when you recentered. Height and arm reach are applied on top.
static float g_rcYaw = 0; static V3 g_rcPos{0, 0, 0}; static std::atomic<bool> g_rcWant{true}; static bool g_rcSay = false; static double g_rcAt = 0;
static const float ARM[4] = {0.88f, 1.f, 1.15f, 1.3f};
static Q4 qmul(Q4 a, Q4 b) { return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                                     a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z}; }
static V3 rcP(V3 p) { V3 d = qrot(yawQ(-g_rcYaw), {p.x - g_rcPos.x, p.y, p.z - g_rcPos.z}); d.y += g_set.height * 0.01f; return d; }
static Q4 rcQ(Q4 q) { return qmul(yawQ(-g_rcYaw), q); }

static void placeInFront(XrPosef head, float dist, V3& pos, Q4& rot, float dy = 0) {
    float yaw = yawOf({head.orientation.x, head.orientation.y, head.orientation.z, head.orientation.w});
    rot = yawQ(yaw); V3 fwd = qrot(rot, {0, 0, -1});
    pos = add({head.position.x, head.position.y + dy, head.position.z}, mul(fwd, dist));
}
// Ray vs a quad facing +Z in its own frame; returns uv in [0,1] (v down) or false.
static bool hitQuad(V3 o, V3 d, V3 qp, Q4 qr, float w, float h, float& u, float& v, float& t) {
    V3 n = qrot(qr, {0, 0, 1}); float den = dot(n, d); if (fabsf(den) < 1e-4f) return false;
    t = dot(n, sub(qp, o)) / den; if (t < 0) return false;
    V3 hp = sub(add(o, mul(d, t)), qp); Q4 qi{-qr.x, -qr.y, -qr.z, qr.w}; V3 lp = qrot(qi, hp);
    u = lp.x / w + 0.5f; v = 0.5f - lp.y / h; return u >= 0 && u <= 1 && v >= 0 && v <= 1;
}
static void buzz(int hand, float amp, int ms) {
    XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION}; v.amplitude = amp; v.duration = (XrDuration)ms * 1000000; v.frequency = XR_FREQUENCY_UNSPECIFIED;
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO}; hi.action = aHaptic; hi.subactionPath = hands[hand]; xrApplyHapticFeedback(g_sess, &hi, (XrHapticBaseHeader*)&v);
}
enum { FB_HOVER, FB_CLICK, FB_OPEN, FB_CLOSE, FB_CONNECTED, FB_LOST, FB_LAUNCH };
static void feedback(int k) {
    bool vib = g_set.clicks & 1, snd = g_set.clicks & 2;
    if (vib) switch (k) {
        case FB_HOVER: buzz(1, 0.18f, 10); break;
        case FB_CLICK: buzz(1, 0.6f, 22); break;
        case FB_OPEN: buzz(0, 0.4f, 30); buzz(1, 0.4f, 30); break;
        case FB_CLOSE: buzz(0, 0.25f, 18); buzz(1, 0.25f, 18); break;
        case FB_CONNECTED: buzz(0, 0.5f, 45); buzz(1, 0.5f, 45); break;
        case FB_LOST: buzz(0, 0.3f, 120); buzz(1, 0.3f, 120); break;
        case FB_LAUNCH: buzz(0, 0.8f, 70); buzz(1, 0.8f, 70); break;
    }
    if (snd) switch (k) {
        case FB_HOVER: sfx(1500, 1500, 0.035f, 0.035f); break;
        case FB_CLICK: sfx(880, 1320, 0.08f, 0.10f); break;
        case FB_OPEN: sfx(520, 1040, 0.16f, 0.10f); break;
        case FB_CLOSE: sfx(1040, 520, 0.14f, 0.08f); break;
        case FB_CONNECTED: sfx(659, 659, 0.22f, 0.10f); sfx(988, 988, 0.35f, 0.10f, 0.12f); break;
        case FB_LOST: sfx(440, 220, 0.35f, 0.10f); break;
        case FB_LAUNCH: sfx(523, 523, 0.2f, 0.09f); sfx(659, 659, 0.2f, 0.09f, 0.09f); sfx(784, 784, 0.2f, 0.09f, 0.18f); sfx(1047, 1047, 0.45f, 0.10f, 0.27f); break;
    }
}
static void doButton(const std::string& id) {
    feedback(id.rfind("g:", 0) == 0 ? FB_LAUNCH : id == "resume" ? FB_CLOSE : FB_CLICK);
    if (id == "resume") g_menuOpen = false;
    else if (id == "recenter") { g_rcWant = true; g_rcSay = true; g_menuOpen = false; }
    else if (id.size() > 2 && id[0] == 'c' && (id[1] == '-' || id[1] == '+' || id[1] == '0')) sendJson("{\"type\":\"charstep\",\"key\":\"" + id.substr(2) + "\",\"dir\":" + (id[1] == '+' ? "1" : "-1") + "}");
    else if (id == "h-" || id == "h+" || id == "h0") { g_set.height = id == "h0" ? 0 : std::max(-100, std::min(100, g_set.height + (id == "h+" ? 5 : -5))); saveSettings(); }
    else if (id.rfind("k:", 0) == 0) sendJson(id == "k:osk" ? std::string("{\"type\":\"osk\"}") : "{\"type\":\"key\",\"k\":\"" + jEsc(id.substr(2)) + "\"}");
    else if (id == "quit") { bool game; { std::lock_guard<std::mutex> l(g_stMx); game = g_gameActive; } if (game) sendJson("{\"type\":\"quitgame\"}"); else g_quit = true; g_menuOpen = false; }
    else if (id.rfind("q:", 0) == 0) { sendJson("{\"type\":\"quality\",\"preset\":\"" + jEsc(id.substr(2)) + "\"}"); std::lock_guard<std::mutex> l(g_stMx); g_preset = id.substr(2); }
    else if (id.rfind("tab", 0) == 0) { g_tab = atoi(id.c_str() + 3); if (g_tab == 6) { g_storeGame.clear(); g_modPage = 0; sendJson("{\"type\":\"games\"}"); sendJson("{\"type\":\"mods\"}"); } }
    else if (id.rfind("sg:", 0) == 0) { g_storeGame = id.substr(3); g_modPage = 0; }
    else if (id == "upd") { openUrl(g_appUrl); g_menuOpen = false; }
    else if (id == "sback") { g_storeGame.clear(); g_modPage = 0; }
    else if (id == "mp-") g_modPage = std::max(0, g_modPage - 1);
    else if (id == "mp+") g_modPage++;
    else if (id.rfind("m:", 0) == 0) {
        std::string j;
        { std::lock_guard<std::mutex> l(g_stMx); size_t i = (size_t)atoi(id.c_str() + 2);
          if (i < g_mods.size()) { const Mod& m = g_mods[i]; g_modMsg = "Working...";
              j = "{\"type\":\"modaction\",\"op\":\"" + std::string(m.on ? "remove" : "install") + "\",\"game\":\"" + jEsc(m.game) + "\",\"" + (m.kind == "pack" ? "pack" : "mod") + "\":\"" + jEsc(m.id) + "\"}"; } }
        if (!j.empty()) sendJson(j);
    }
    else if (id == "pg-") g_gamePage = std::max(0, g_gamePage - 1);
    else if (id == "pg+") g_gamePage++;
    else if (id.rfind("s:", 0) == 0) {
        size_t c2 = id.find(':', 2); std::string k = id.substr(2, c2 - 2); int v = atoi(id.c_str() + c2 + 1);
        if (k == "theme") g_set.theme = v; else if (k == "sharp") g_set.sharpen = v; else if (k == "screen") { g_set.screen = v; g_screenPlaced = false; }
        else if (k == "arm") g_set.arm = std::max(0, std::min(3, v));
        else if (k == "saver") { g_set.saver = std::max(0, std::min(2, v)); applyPower(); }
        else if (k == "micclean") { g_set.micClean = v ? 1 : 0; if (g_mic) { AAudioStream_requestStop(g_mic); AAudioStream_close(g_mic); g_mic = nullptr; } g_micNext = 0; }
        else if (k == "lead") g_set.lead = std::max(0, std::min(3, v));
        else if (k == "vol") { g_set.vol = std::max(0, std::min(4, v)); g_vol = VOL_GAIN[g_set.vol]; }
        else if (k == "hz") { g_set.smooth90 = v ? 1 : 0; applyHz(); }
        else if (k == "steady") g_set.steady = std::max(0, std::min(3, v));
        else if (k == "rumble") g_set.rumble = std::max(0, std::min(3, v));
        else if (k == "hud") g_set.hud = v; else if (k == "clicks") g_set.clicks = v; else if (k == "up") g_set.upscale = v; else if (k == "mic") { g_set.mic = v; g_micAsked = false; g_micNext = 0; }
        if (k == "hz") sendJson(g_set.smooth90 ? "{\"type\":\"hz\",\"hz\":90}" : "{\"type\":\"hz\",\"hz\":72}");
        saveSettings();
    }
    else if (id == "peek") { g_peek = !g_peek; sendJson(std::string("{\"type\":\"peek\",\"on\":") + (g_peek ? "true}" : "false}")); g_menuOpen = false; }
    else if (id.rfind("g:", 0) == 0) { sendJson("{\"type\":\"launch\",\"id\":\"" + jEsc(id.substr(2)) + "\"}"); g_menuOpen = false; std::lock_guard<std::mutex> l(g_stMx); g_status = "Starting game on your PC..."; }
    g_uiDirty = 1;
}

static void frame() {
    XrFrameState fs{XR_TYPE_FRAME_STATE}; XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO}; if (XR_FAILED(xrWaitFrame(g_sess, &wi, &fs))) return;
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO}; xrBeginFrame(g_sess, &bi);
    XrTime T = fs.predictedDisplayTime;

    // ---- input ----
    XrActiveActionSet as{g_aset, XR_NULL_PATH}; XrActionsSyncInfo sy{XR_TYPE_ACTIONS_SYNC_INFO}; sy.countActiveActionSets = 1; sy.activeActionSets = &as;
    if (g_focused) xrSyncActions(g_sess, &sy);
    auto getF = [](XrAction a, int h) { XrActionStateGetInfo g{XR_TYPE_ACTION_STATE_GET_INFO}; g.action = a; g.subactionPath = hands[h]; XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT}; xrGetActionStateFloat(g_sess, &g, &s); return s.isActive ? s.currentState : 0.f; };
    auto getB = [](XrAction a, int h) { XrActionStateGetInfo g{XR_TYPE_ACTION_STATE_GET_INFO}; g.action = a; g.subactionPath = hands[h]; XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN}; xrGetActionStateBoolean(g_sess, &g, &s); return s.isActive && s.currentState; };
    auto getV = [](XrAction a, int h) { XrActionStateGetInfo g{XR_TYPE_ACTION_STATE_GET_INFO}; g.action = a; g.subactionPath = hands[h]; XrActionStateVector2f s{XR_TYPE_ACTION_STATE_VECTOR2F}; xrGetActionStateVector2f(g_sess, &g, &s); return s.isActive ? s.currentState : XrVector2f{0, 0}; };

    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION}; xrLocateSpace(g_viewSpace, g_space, T, &head);
    XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO}; vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; vli.displayTime = T; vli.space = g_space;
    XrViewState vs{XR_TYPE_VIEW_STATE}; XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; uint32_t nv = 0; xrLocateViews(g_sess, &vli, &vs, 2, &nv, views);
    bool headOk = (head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
    if (g_rcAt > 0 && nowSec() >= g_rcAt) { g_rcAt = 0; g_rcWant = true; }
    if (headOk && g_rcWant.exchange(false)) {
        g_rcYaw = yawOf({head.pose.orientation.x, head.pose.orientation.y, head.pose.orientation.z, head.pose.orientation.w});
        g_rcPos = {head.pose.position.x, 0, head.pose.position.z}; g_screenPlaced = false;
        if (g_rcSay) { g_rcSay = false; toast("Recentered"); feedback(FB_CONNECTED); } LOG("recentered");
    }
    if (headOk && !g_screenPlaced) { placeInFront(head.pose, 1.0f + SCREEN_W[g_set.screen] * 0.55f, g_screenPos, g_screenRot); g_screenPlaced = true; }

    XrSpaceLocation grip[2]{{XR_TYPE_SPACE_LOCATION}, {XR_TYPE_SPACE_LOCATION}}, aim[2]{{XR_TYPE_SPACE_LOCATION}, {XR_TYPE_SPACE_LOCATION}};
    // Raw: where the controller is right now, with no prediction at all. Otherwise: where it will be when you see the frame, plus the lead.
    const bool raw = g_set.lead == 0; XrTime handT = T + (XrTime)LEAD_MS[g_set.lead] * 1000000;
    if (raw) { static PFN_xrConvertTimespecTimeToTimeKHR conv = [] { PFN_xrConvertTimespecTimeToTimeKHR f = nullptr; xrGetInstanceProcAddr(g_inst, "xrConvertTimespecTimeToTimeKHR", (PFN_xrVoidFunction*)&f); return f; }();
        timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); XrTime nowT; if (conv && XR_SUCCEEDED(conv(g_inst, &ts, &nowT))) handT = nowT; }
    for (int h = 0; h < 2; h++) { xrLocateSpace(gripSp[h], g_space, handT, &grip[h]); xrLocateSpace(aimSp[h], g_space, T, &aim[h]); }
    float trig[2], sq[2]; XrVector2f stick[2]; bool sc[2], ba[2], bb[2];
    for (int h = 0; h < 2; h++) { trig[h] = getF(aTrig, h); sq[h] = getF(aSqueeze, h); stick[h] = getV(aStick, h); sc[h] = getB(aStickClick, h); ba[h] = getB(aA, h); bb[h] = getB(aB, h); }
    bool menuBtn = getB(aMenu, 0);

    // ---- ArcLink menu: left â˜° toggles; holding both sticks in for 0.6 s works too; B/Y closes ----
    double now = nowSec();
    { int ms = g_micState; micTick(g_set.mic != 0, now); if (ms != g_micState) g_uiDirty = 1; }
    if (sc[0] && sc[1]) { if (!g_bothSticksSince) g_bothSticksSince = now; } else g_bothSticksSince = 0;
    bool sticksOpen = g_bothSticksSince && now - g_bothSticksSince > 0.6;
    static double menuDownAt = 0;
    if (menuBtn && !g_prevMenuBtn) menuDownAt = now;
    if (menuBtn && menuDownAt > 0 && now - menuDownAt > 0.7) { menuDownAt = 0; g_rcWant = true; g_rcSay = true; }   // held: recenter
    bool menuTap = !menuBtn && g_prevMenuBtn && menuDownAt > 0; if (!menuBtn) menuDownAt = 0;
    if (menuTap || (sticksOpen && !g_menuOpen)) {
        g_menuOpen = !g_menuOpen; g_bothSticksSince = sticksOpen ? -1e9 : 0; g_uiDirty = 1; feedback(g_menuOpen ? FB_OPEN : FB_CLOSE);
        if (g_menuOpen) { placeInFront(head.pose, 1.3f, g_menuPos, g_menuRot, -0.1f); sendJson("{\"type\":\"games\"}"); }
    }
    g_prevMenuBtn = menuBtn;
    bool bNow = bb[0] || bb[1]; if (g_menuOpen && bNow && !g_prevB) { g_menuOpen = false; g_uiDirty = 1; feedback(FB_CLOSE); } g_prevB = bNow;
    { static int prevConn = -1; int cn = g_connected ? 1 : 0; if (prevConn >= 0 && cn != prevConn) feedback(cn ? FB_CONNECTED : FB_LOST); prevConn = cn; }

    bool gameActive, haveVideo = g_haveFrame && now - g_lastVideo < 3; { std::lock_guard<std::mutex> l(g_stMx); gameActive = g_gameActive; }
    bool gameView = haveVideo && g_vSbs && !g_curMeta.empty();
    bool showPanel = g_menuOpen || !haveVideo;

    // laser from the right hand onto the panel (menu) or the flat screen (desktop mouse)
    V3 ro{aim[1].pose.position.x, aim[1].pose.position.y, aim[1].pose.position.z};
    Q4 rq{aim[1].pose.orientation.x, aim[1].pose.orientation.y, aim[1].pose.orientation.z, aim[1].pose.orientation.w};
    V3 rd = qrot(rq, {0, 0, -1}); float hitT = -1; bool aimOk = (aim[1].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
    bool trigDown = trig[1] > 0.6f, trigEdge = trigDown && !g_prevTrig; g_prevTrig = trigDown;
    if (g_menuOpen && aimOk) {
        float u, v, t; std::string hv;
        if (hitQuad(ro, rd, g_menuPos, g_menuRot, MENU_W, MENU_H, u, v, t)) {
            hitT = t; int px = (int)(u * g_canvas.w), py = (int)(v * g_canvas.h);
            for (auto& b : g_buttons) if (px >= b.x && px < b.x + b.w && py >= b.y && py < b.y + b.h) hv = b.id;
            if (trigEdge && !hv.empty()) doButton(hv);
        }
        if (hv != g_hover) {
            g_hover = hv; g_uiDirty = 1;
            if (!hv.empty()) feedback(FB_HOVER);
        }
    } else if (haveVideo && !gameView && !g_menuOpen) {   // desktop: point and click
        float aspect = g_vh ? (float)(g_vSbs ? g_vw / 2 : g_vw) / g_vh : 16.f / 9; float sw = SCREEN_W[g_set.screen], sh = sw / aspect;
        if (fabsf(stick[0].y) > 0.3f) g_screenPos = add(g_screenPos, mul(qrot(g_screenRot, {0, 0, -1}), stick[0].y * 0.02f));
        float u, v, t; std::string hv;
        float bh = sw * g_bar.h / g_bar.w; V3 bp = add(g_screenPos, qrot(g_screenRot, {0, -(sh / 2 + bh / 2 + 0.05f), 0}));
        if (aimOk && !hitQuad(ro, rd, g_screenPos, g_screenRot, sw, sh, u, v, t) && hitQuad(ro, rd, bp, g_screenRot, sw, bh, u, v, t)) {
            hitT = t; int px = (int)(u * g_bar.w), py = (int)(v * g_bar.h);
            for (auto& b : g_barButtons) if (px >= b.x && px < b.x + b.w && py >= b.y && py < b.y + b.h) hv = b.id;
            if (trigEdge && !hv.empty()) doButton(hv);
        }
        if (hv != g_hover) { g_hover = hv; g_barDirty = 1; if (!hv.empty()) feedback(FB_HOVER); }
        if (aimOk && hitQuad(ro, rd, g_screenPos, g_screenRot, sw, sh, u, v, t)) {
            hitT = t; int b = (trigDown ? 1 : 0) | (sq[1] > 0.6f ? 2 : 0);
            // Hands shake: hold the pointer still while a button is down, until you clearly mean to drag. Otherwise clicks turn into drags.
            static float pu = 0, pv = 0; static bool drag = false;
            if (b && !g_lastMouseB) { pu = u; pv = v; drag = false; }
            if (b && !drag) { if (hypotf((u - pu) * sw, (v - pv) * sh) > STEADY_M[g_set.steady]) drag = true; else { u = pu; v = pv; } }
            if (now - g_lastMouse > 1 / 60.0 || b != g_lastMouseB) {
                char m[96]; snprintf(m, sizeof m, "{\"type\":\"mouse\",\"x\":%.4f,\"y\":%.4f,\"b\":%d}", u, v, b); sendJson(m); g_lastMouse = now; g_lastMouseB = b;
                if (fabsf(stick[1].y) > 0.3f) { snprintf(m, sizeof m, "{\"type\":\"wheel\",\"d\":%d}", (int)(-stick[1].y * 60)); sendJson(m); }
            }
        }
    }

    // ---- tracking up to the PC (every frame; this drives the game) ----
    if (g_connected && headOk) {
        auto& hp = head.pose; char m[1400]; int k = 0;
        XrFovf f = views[0].fov; float ipd = sqrtf(powf(views[0].pose.position.x - views[1].pose.position.x, 2) + powf(views[0].pose.position.y - views[1].pose.position.y, 2) + powf(views[0].pose.position.z - views[1].pose.position.z, 2));
        V3 H = rcP({hp.position.x, hp.position.y, hp.position.z}); Q4 HQ = rcQ({hp.orientation.x, hp.orientation.y, hp.orientation.z, hp.orientation.w});
        V3 shoulder = add(H, {0, -0.2f, 0});
        k += snprintf(m + k, sizeof m - k, "{\"type\":\"pose\",\"h\":{\"p\":[%.4f,%.4f,%.4f],\"q\":[%.5f,%.5f,%.5f,%.5f]},\"fov\":[%.4f,%.4f,%.4f,%.4f],\"ipd\":%.4f,\"ui\":%d,\"c\":{",
            H.x, H.y, H.z, HQ.x, HQ.y, HQ.z, HQ.w,
            tanf(f.angleLeft), tanf(f.angleRight), tanf(f.angleUp), tanf(f.angleDown), ipd, g_menuOpen || g_peek ? 1 : 0);   // the game ignores the controllers while you use the menu or the desktop
        bool first = true;
        for (int h = 0; h < 2; h++) {
            if (!(grip[h].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) continue;
            auto& gr = grip[h].pose;
            V3 GP = rcP({gr.position.x, gr.position.y, gr.position.z}); if (!raw) GP = add(shoulder, mul(sub(GP, shoulder), ARM[g_set.arm]));
            Q4 GQ = rcQ({gr.orientation.x, gr.orientation.y, gr.orientation.z, gr.orientation.w});
            struct { V3 position; Q4 orientation; } g{GP, GQ};
            // xr-standard gamepad order: 0 trigger, 1 squeeze, 2 -, 3 stick click, 4 A/X, 5 B/Y; axes 2,3 = stick (y down)
            k += snprintf(m + k, sizeof m - k, "%s\"%s\":{\"p\":[%.4f,%.4f,%.4f],\"q\":[%.5f,%.5f,%.5f,%.5f],\"b\":[%.3f,%.3f,0,%d,%d,%d,0],\"ax\":[0,0,%.3f,%.3f]}",
                first ? "" : ",", h ? "right" : "left", g.position.x, g.position.y, g.position.z, g.orientation.x, g.orientation.y, g.orientation.z, g.orientation.w,
                trig[h], sq[h], sc[h] ? 1 : 0, ba[h] ? 1 : 0, bb[h] ? 1 : 0, stick[h].x, -stick[h].y);
            first = false;
        }
        static uint32_t poseN = 0; poseN++;
        k += snprintf(m + k, sizeof m - k, "},\"n\":%u,\"raw\":%d}", poseN, raw ? 1 : 0);
        if (g_udpOk) sendto(g_udpSock, m, k, 0, (sockaddr*)&g_poseTo, sizeof g_poseTo);
        if (!g_udpOk || !g_poseUdp || poseN % 8 == 0) sendJson(std::string(m, k));
    }
    // ---- vibration from the game ----
    { std::vector<Hap> hs; { std::lock_guard<std::mutex> l(g_stMx); hs.swap(g_haps); }
      for (auto& h : hs) { XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION}; if (!g_set.rumble) continue; v.amplitude = std::min(1.f, h.amp * (g_set.rumble == 1 ? 0.5f : g_set.rumble == 3 ? 1.5f : 1.f)); v.duration = (XrDuration)(std::max(10.f, h.ms) * 1e6); v.frequency = XR_FREQUENCY_UNSPECIFIED;
        XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO}; hi.action = aHaptic; hi.subactionPath = hands[h.hand]; xrApplyHapticFeedback(g_sess, &hi, (XrHapticBaseHeader*)&v); } }

    // ---- render ----
    latchVideo();
    gameView = g_haveFrame && g_vSbs && !g_curMeta.empty();
    double tnow = nowSec() - g_t0;
    // loading screen animates at 12 Hz (drawn on the CPU); the menu redraws only when something changes
    if (showPanel && !g_menuOpen && now - g_lastPanelDraw > (g_set.saver ? 1 / 6.0 : 1 / 12.0)) g_uiDirty = 1;
    if (g_menuOpen && g_tab == 0 && now - g_lastPanelDraw > 1.0) g_uiDirty = 1;
    bool toastOn = now < g_toastUntil;
    if (toastOn && g_toastDirty) { g_toastDirty = false; drawToast(g_hud, g_toast); g_lastHudDraw = 0;
        glBindTexture(GL_TEXTURE_2D, g_hudTex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_hud.w, g_hud.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_hud.px.data()); }
    if (haveVideo && !gameView && !g_menuOpen && g_barDirty) { g_barDirty = 0; drawBar(g_bar);
        glBindTexture(GL_TEXTURE_2D, g_barTex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_bar.w, g_bar.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_bar.px.data()); glGenerateMipmap(GL_TEXTURE_2D); }
    if (g_menuOpen) g_barDirty = 1;
    { static double lastPing = 0; if (g_connected && now - lastPing > 1) { lastPing = now; char pj[80]; snprintf(pj, sizeof pj, "{\"type\":\"ping\",\"t\":%.4f}", nowSec()); sendJson(pj); } }
    if (!toastOn && g_set.hud && gameView && now - g_lastHudDraw > 1.0) { drawHud(g_hud); g_lastHudDraw = now;
        glBindTexture(GL_TEXTURE_2D, g_hudTex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_hud.w, g_hud.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_hud.px.data()); }
    if (headOk) { float hy = yawOf({head.pose.orientation.x, head.pose.orientation.y, head.pose.orientation.z, head.pose.orientation.w});
        if (!g_loadYawSet) { g_loadYaw = hy; g_loadYawSet = true; }
        float d = atan2f(sinf(hy - g_loadYaw), cosf(hy - g_loadYaw)); if (fabsf(d) > 0.35f) g_loadYaw += d * 0.04f; }   // loading panel lazily follows your gaze
    if (showPanel && g_uiDirty.exchange(0)) {
        g_lastPanelDraw = now;
        if (g_menuOpen) drawMenu(g_canvas); else drawStatus(g_canvas, tnow);
        glBindTexture(GL_TEXTURE_2D, g_uiTex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_canvas.w, g_canvas.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_canvas.px.data()); glGenerateMipmap(GL_TEXTURE_2D);
    }
    std::vector<XrCompositionLayerProjectionView> pv(2, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
    bool render = fs.shouldRender && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
    if (render) for (int e = 0; e < 2; e++) {
        Eye& E = g_eyes[e]; uint32_t ii; XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO}; xrAcquireSwapchainImage(E.sc, &ai, &ii);
        XrSwapchainImageWaitInfo wi2{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi2.timeout = XR_INFINITE_DURATION; xrWaitSwapchainImage(E.sc, &wi2);
        glBindFramebuffer(GL_FRAMEBUFFER, E.fbo); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, E.imgs[ii].image, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, E.depth);
        const int rw = g_set.saver == 2 ? E.w * 4 / 5 : E.w, rh = g_set.saver == 2 ? E.h * 4 / 5 : E.h;
        glViewport(0, 0, rw, rh); glClearColor(0.02f, 0.02f, 0.04f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        XrPosef ep = views[e].pose; Q4 eq{ep.orientation.x, ep.orientation.y, ep.orientation.z, ep.orientation.w}; V3 epos{ep.position.x, ep.position.y, ep.position.z};
        M4 VP = mmul(mproj(views[e].fov, 0.05f, 200.f), mview(eq, epos));
        if (!gameView) {   // the ArcLink world behind the loading screen, menu and desktop
            const Theme& th = THEMES[g_set.theme]; glUseProgram(g_progEnv);
            XrFovf f = views[e].fov; glUniform4f(glGetUniformLocation(g_progEnv, "tans"), tanf(f.angleLeft), tanf(f.angleRight), tanf(f.angleUp), tanf(f.angleDown));
            M4 r = mpose(eq, {0, 0, 0}); float r3[9] = {r.m[0], r.m[1], r.m[2], r.m[4], r.m[5], r.m[6], r.m[8], r.m[9], r.m[10]};
            glUniformMatrix3fv(glGetUniformLocation(g_progEnv, "rot"), 1, GL_FALSE, r3);
            glUniform3f(glGetUniformLocation(g_progEnv, "eye"), epos.x, epos.y, epos.z);
            glUniform1f(glGetUniformLocation(g_progEnv, "t"), (float)tnow); glUniform1f(glGetUniformLocation(g_progEnv, "ring"), haveVideo ? 0.f : 1.f);
            glUniform1f(glGetUniformLocation(g_progEnv, "ringYaw"), g_loadYaw);
            glUniform3fv(glGetUniformLocation(g_progEnv, "sky"), 1, th.sky); glUniform3fv(glGetUniformLocation(g_progEnv, "hor"), 1, th.horizon);
            glUniform3fv(glGetUniformLocation(g_progEnv, "flo"), 1, th.floor); glUniform3fv(glGetUniformLocation(g_progEnv, "acc"), 1, th.accent);
            glDisable(GL_BLEND); glBindVertexArray(g_vao); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); glEnable(GL_BLEND);
        }
        if (gameView) {
            // Timewarp: the eye picture as a far quad at the head orientation it was rendered with, centred on the eye NOW.
            // Turning your head is world-locked at display rate, however old the frame is.
            const float* m = g_curMeta.data(); float L = m[7 + e * 4], R = m[8 + e * 4], U = m[9 + e * 4], D = m[10 + e * 4], d = 50;
            M4 place{}; place.m[0] = (R - L) * d; place.m[5] = (U - D) * d; place.m[10] = 1; place.m[12] = (L + R) / 2 * d; place.m[13] = (U + D) / 2 * d; place.m[14] = -d; place.m[15] = 1;
            M4 model = mmul(mpose(qmul(yawQ(g_rcYaw), {m[0], m[1], m[2], m[3]}), epos), place);
            drawQuad(g_progExt, GL_TEXTURE_EXTERNAL_OES, g_vidTex, mmul(VP, model), e * 0.5f, 0, 0.5f, 1, g_menuOpen ? 0.45f : 1, g_menuOpen ? 0.45f : 1, g_menuOpen ? 0.45f : 1);
        } else if (g_haveFrame && haveVideo) {   // desktop / flat video on a big screen
            float aspect = g_vh ? (float)(g_vSbs ? g_vw / 2 : g_vw) / g_vh : 16.f / 9; float sw = SCREEN_W[g_set.screen], sh = sw / aspect;
            drawQuad(g_progExt, GL_TEXTURE_EXTERNAL_OES, g_vidTex, mmul(VP, mpose(g_screenRot, g_screenPos, {sw, sh, 1})), 0, 0, g_vSbs ? 0.5f : 1, 1);
            if (!g_menuOpen) { float bh = sw * g_bar.h / g_bar.w; V3 bp = add(g_screenPos, qrot(g_screenRot, {0, -(sh / 2 + bh / 2 + 0.05f), 0}));
                drawQuad(g_prog2d, GL_TEXTURE_2D, g_barTex, mmul(VP, mpose(g_screenRot, bp, {sw, bh, 1})), 0, 0, 1, 1); }
        }
        if (showPanel) {
            V3 pp; Q4 pr;
            if (g_menuOpen) { pp = g_menuPos; pr = g_menuRot; } else { pr = yawQ(g_loadYaw); pp = add({head.pose.position.x, head.pose.position.y - 0.08f, head.pose.position.z}, qrot(pr, {0, 0, -1.7f})); }   // loading panel
            drawQuad(g_prog2d, GL_TEXTURE_2D, g_uiTex, mmul(VP, mpose(pr, pp, {MENU_W, MENU_H, 1})), 0, 0, 1, 1);
        }
        if (toastOn || (g_set.hud && gameView && !g_menuOpen)) {   // small stats strip (or a short message), low in your view
            Q4 hq{head.pose.orientation.x, head.pose.orientation.y, head.pose.orientation.z, head.pose.orientation.w};
            V3 hp = add({head.pose.position.x, head.pose.position.y, head.pose.position.z}, qrot(hq, {0, toastOn ? -0.2f : -0.32f, -1.1f}));
            drawQuad(g_prog2d, GL_TEXTURE_2D, g_hudTex, mmul(VP, mpose(hq, hp, {0.42f, 0.054f, 1})), 0, 0, 1, 1);
        }
        if (aimOk && (g_menuOpen || (haveVideo && !gameView))) {   // laser + dot
            float len = hitT > 0 ? hitT : 2.f;
            V3 mid = add(ro, mul(rd, len / 2));
            Q4 beam = rq;   // thin quad along the ray, rotated to lie in the aim's XZ plane
            M4 lm = mmul(mpose(beam, mid), M4{{0.004f, 0, 0, 0, 0, 0, -len, 0, 0, 1, 0, 0, 0, 0, 0, 1}});
            drawQuad(g_prog2d, GL_TEXTURE_2D, g_whiteTex, mmul(VP, lm), 0, 0, 1, 1, 0.45f, 0.55f, 1, 0.8f);
            if (hitT > 0) { V3 hp = add(ro, mul(rd, hitT - 0.005f)); drawQuad(g_prog2d, GL_TEXTURE_2D, g_whiteTex, mmul(VP, mpose(g_menuOpen ? g_menuRot : g_screenRot, hp, {0.018f, 0.018f, 1})), 0, 0, 1, 1, 1, 1, 1, 1); }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO}; xrReleaseSwapchainImage(E.sc, &ri);
        pv[e].pose = views[e].pose; pv[e].fov = views[e].fov; pv[e].subImage.swapchain = E.sc; pv[e].subImage.imageRect = {{0, 0}, {rw, rh}};
    }
    XrCompositionLayerSettingsFB ls{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};   // Quest compositor sharpening / super-resolution
    const int sharpen = g_set.saver == 2 ? 0 : g_set.sharpen;
    if (sharpen == 1) ls.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB | XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB | XR_COMPOSITION_LAYER_SETTINGS_AUTO_LAYER_FILTER_BIT_META;
    if (sharpen == 2) ls.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB | XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB | XR_COMPOSITION_LAYER_SETTINGS_AUTO_LAYER_FILTER_BIT_META;
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION}; layer.space = g_space;
    if (g_hasLayerSettings && sharpen) layer.next = &ls; layer.viewCount = 2; layer.views = pv.data();
    const XrCompositionLayerBaseHeader* layers[] = {(XrCompositionLayerBaseHeader*)&layer};
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO}; ei.displayTime = T; ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = render ? 1 : 0; ei.layers = layers; xrEndFrame(g_sess, &ei);
}

static void onAppCmd(android_app*, int32_t cmd) { if (cmd == APP_CMD_DESTROY) g_quit = true; }

void android_main(android_app* app) {
    app->onAppCmd = onAppCmd;
    g_dataDir = app->activity->internalDataPath ? app->activity->internalDataPath : "/sdcard";
    JNIEnv* env; app->activity->vm->AttachCurrentThread(&env, nullptr); g_env = env; g_act = app->activity->clazz;
    loadSettings();

    PFN_xrInitializeLoaderKHR initLoader = nullptr; xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&initLoader);
    XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR}; li.applicationVM = app->activity->vm; li.applicationContext = app->activity->clazz;
    if (initLoader) initLoader((XrLoaderInitInfoBaseHeaderKHR*)&li);

    uint32_t ne = 0; xrEnumerateInstanceExtensionProperties(nullptr, 0, &ne, nullptr);
    std::vector<XrExtensionProperties> exts(ne, {XR_TYPE_EXTENSION_PROPERTIES}); xrEnumerateInstanceExtensionProperties(nullptr, ne, &ne, exts.data());
    std::vector<const char*> want = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME};
    for (const char* opt : {"XR_FB_display_refresh_rate", "XR_EXT_performance_settings", "XR_FB_composition_layer_settings", "XR_KHR_convert_timespec_time"}) for (auto& e : exts) if (!strcmp(e.extensionName, opt)) want.push_back(opt);
    for (auto w : want) if (!strcmp(w, "XR_FB_composition_layer_settings")) g_hasLayerSettings = true;
    XrInstanceCreateInfoAndroidKHR ia{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR}; ia.applicationVM = app->activity->vm; ia.applicationActivity = app->activity->clazz;
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO}; ci.next = &ia; strcpy(ci.applicationInfo.applicationName, "ArcLink"); ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    ci.enabledExtensionCount = (uint32_t)want.size(); ci.enabledExtensionNames = want.data();
    if (XR_FAILED(xrCreateInstance(&ci, &g_inst))) { LOG("xrCreateInstance failed"); ANativeActivity_finish(app->activity); return; }
    XrSystemGetInfo sg{XR_TYPE_SYSTEM_GET_INFO}; sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY; XRC(xrGetSystem(g_inst, &sg, &g_sys));
    PFN_xrGetOpenGLESGraphicsRequirementsKHR req = nullptr; xrGetInstanceProcAddr(g_inst, "xrGetOpenGLESGraphicsRequirementsKHR", (PFN_xrVoidFunction*)&req);
    XrGraphicsRequirementsOpenGLESKHR gr{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR}; if (req) req(g_inst, g_sys, &gr);
    initGL(); initActions();
    XrGraphicsBindingOpenGLESAndroidKHR gb{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR}; gb.display = g_dpy; gb.config = g_cfg; gb.context = g_ctx;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO}; sci.next = &gb; sci.systemId = g_sys;
    if (XR_FAILED(xrCreateSession(g_inst, &sci, &g_sess))) { LOG("xrCreateSession failed"); ANativeActivity_finish(app->activity); return; }
    initSessionObjects();

    std::thread uv(udpVideoThread); for (int i = 0; i < 50 && !g_udpPort; i++) usleep(2000);
    std::thread net(netThread), out(outputThread);
    while (!g_quit && !app->destroyRequested) {
        int events; android_poll_source* src;
        while (ALooper_pollOnce(g_running ? 0 : 100, nullptr, &events, (void**)&src) >= 0) { if (src) src->process(app, src); if (app->destroyRequested) break; }
        XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(g_inst, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                auto* sc = (XrEventDataSessionStateChanged*)&ev; LOG("session state %d", sc->state);
                if (sc->state == XR_SESSION_STATE_READY) { XrSessionBeginInfo b{XR_TYPE_SESSION_BEGIN_INFO}; b.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; XRC(xrBeginSession(g_sess, &b)); g_running = true; }
                else if (sc->state == XR_SESSION_STATE_STOPPING) { xrEndSession(g_sess); g_running = false; }
                else if (sc->state == XR_SESSION_STATE_EXITING || sc->state == XR_SESSION_STATE_LOSS_PENDING) g_quit = true;
                g_focused = sc->state == XR_SESSION_STATE_FOCUSED;
            } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                LOG("headset recentered"); g_rcAt = nowSec() + 0.4; g_rcSay = true;
            }
            ev = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        if (g_running) frame();
    }
    g_quit = true;
    { std::lock_guard<std::mutex> l(g_sendMx); if (g_sock >= 0) shutdown(g_sock, SHUT_RDWR); }
    net.join(); out.join(); uv.join();
    { std::lock_guard<std::mutex> l(g_cMx); destroyCodec(); }
    if (g_aStream) { AAudioStream_requestStop(g_aStream); AAudioStream_close(g_aStream); g_aStream = nullptr; }
    if (g_running) xrRequestExitSession(g_sess);
    xrDestroySession(g_sess); xrDestroyInstance(g_inst);
    app->activity->vm->DetachCurrentThread();
    ANativeActivity_finish(app->activity);
    // Android may start android_main again in this same process; all the statics above (quit flag, sockets,
    // decoder, GL images from the old display) would be stale and crash or hang it. End the process instead,
    // so the next launch always starts clean.
    LOG("app closed cleanly"); _exit(0);
}
