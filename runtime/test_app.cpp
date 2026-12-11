// Acts like an OpenXR D3D11 game: loads arclink_xr.dll the way the loader does, then runs a full
// session (actions, spaces, stereo swapchains, 240 frames). Left eye is drawn red, right eye blue.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include "openxr/openxr.h"
#include "openxr/openxr_platform.h"
#include "openxr/openxr_loader_negotiation.h"
#include <cstdio>
#include <vector>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "ws2_32.lib")

static int portShift() { const char* e = getenv("ARCLINK_PORT_SHIFT"); return e ? atoi(e) : 0; }   // tests run beside the real ArcLink
static PFN_xrGetInstanceProcAddr gipa;
static XrInstance inst = XR_NULL_HANDLE;
static int fails = 0;
#define CHK(x) do { XrResult r_ = (x); if (XR_FAILED(r_)) { printf("FAIL %s -> %d\n", #x, r_); fails++; return 1; } } while (0)
template <class T> T fn(const char* n) { PFN_xrVoidFunction f = nullptr; gipa(inst, n, &f); if (!f) { printf("missing %s\n", n); fails++; } return (T)f; }
#define FN(n) auto n = fn<PFN_##n>(#n)

int main() {
    // Fake headset tracking: head at 1.7 m looking forward, right controller trigger held.
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    SOCKET us = socket(AF_INET, SOCK_DGRAM, 0); sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((u_short)(9944 + portShift())); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    float pkt[44] = {0, 1.7f, 0, 0, 0, 0, 1, -1.0f, 0.9f, 0.9f, -1.1f, 0.064f,
                     -0.2f, 1.2f, -0.3f, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1,
                     0.2f, 1.2f, -0.3f, 0, 0, 0, 1, 1.0f, 0, 0.5f, 0, 1, 0, 0, 0, 1};

    HMODULE dll = LoadLibraryA("arclink_xr.dll"); if (!dll) { printf("cannot load dll\n"); return 1; }
    auto neg = (PFN_xrNegotiateLoaderRuntimeInterface)GetProcAddress(dll, "xrNegotiateLoaderRuntimeInterface");
    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION, sizeof li, 1, 1, XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 1, 0xffffffff)};
    XrNegotiateRuntimeRequest rr{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, XR_RUNTIME_INFO_STRUCT_VERSION, sizeof rr};
    CHK(neg(&li, &rr)); gipa = rr.getInstanceProcAddr;

    FN(xrCreateInstance);
    const char* ext[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO}; ici.enabledExtensionCount = 1; ici.enabledExtensionNames = ext;
    strcpy_s(ici.applicationInfo.applicationName, "ArcLink Test"); ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    CHK(xrCreateInstance(&ici, &inst));
    FN(xrGetSystem); FN(xrGetD3D11GraphicsRequirementsKHR); FN(xrCreateSession); FN(xrPollEvent); FN(xrBeginSession);
    FN(xrEnumerateViewConfigurationViews); FN(xrCreateSwapchain); FN(xrEnumerateSwapchainImages); FN(xrCreateReferenceSpace);
    FN(xrWaitFrame); FN(xrBeginFrame); FN(xrEndFrame); FN(xrLocateViews); FN(xrAcquireSwapchainImage); FN(xrWaitSwapchainImage);
    FN(xrReleaseSwapchainImage); FN(xrStringToPath); FN(xrCreateActionSet); FN(xrCreateAction); FN(xrSuggestInteractionProfileBindings);
    FN(xrAttachSessionActionSets); FN(xrSyncActions); FN(xrGetActionStateFloat); FN(xrCreateActionSpace); FN(xrLocateSpace);
    FN(xrRequestExitSession); FN(xrEndSession); FN(xrDestroySession); FN(xrDestroyInstance);

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO}; sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY; XrSystemId sys; CHK(xrGetSystem(inst, &sgi, &sys));
    XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR}; CHK(xrGetD3D11GraphicsRequirementsKHR(inst, sys, &req));
    ID3D11Device* dev; ID3D11DeviceContext* ctx;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    XrGraphicsBindingD3D11KHR gb{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR}; gb.device = dev;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO, &gb}; sci.systemId = sys; XrSession ses; CHK(xrCreateSession(inst, &sci, &ses));

    // actions
    XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO}; strcpy_s(asi.actionSetName, "game"); strcpy_s(asi.localizedActionSetName, "Game");
    XrActionSet set; CHK(xrCreateActionSet(inst, &asi, &set));
    XrPath hands[2]; xrStringToPath(inst, "/user/hand/left", &hands[0]); xrStringToPath(inst, "/user/hand/right", &hands[1]);
    XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO}; aci.countSubactionPaths = 2; aci.subactionPaths = hands;
    aci.actionType = XR_ACTION_TYPE_FLOAT_INPUT; strcpy_s(aci.actionName, "fire"); strcpy_s(aci.localizedActionName, "Fire"); XrAction fire; CHK(xrCreateAction(set, &aci, &fire));
    aci.actionType = XR_ACTION_TYPE_POSE_INPUT; strcpy_s(aci.actionName, "hand"); strcpy_s(aci.localizedActionName, "Hand"); XrAction poseA; CHK(xrCreateAction(set, &aci, &poseA));
    aci.actionType = XR_ACTION_TYPE_VIBRATION_OUTPUT; strcpy_s(aci.actionName, "buzz"); strcpy_s(aci.localizedActionName, "Buzz"); XrAction buzzA; CHK(xrCreateAction(set, &aci, &buzzA));
    FN(xrApplyHapticFeedback);
    XrPath p[5], prof; xrStringToPath(inst, "/user/hand/right/output/haptic", &p[4]); xrStringToPath(inst, "/user/hand/left/input/trigger/value", &p[0]); xrStringToPath(inst, "/user/hand/right/input/trigger/value", &p[1]);
    xrStringToPath(inst, "/user/hand/left/input/grip/pose", &p[2]); xrStringToPath(inst, "/user/hand/right/input/grip/pose", &p[3]);
    xrStringToPath(inst, "/interaction_profiles/oculus/touch_controller", &prof);
    XrActionSuggestedBinding sb[5] = {{fire, p[0]}, {fire, p[1]}, {poseA, p[2]}, {poseA, p[3]}, {buzzA, p[4]}};
    XrInteractionProfileSuggestedBinding isb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING}; isb.interactionProfile = prof; isb.countSuggestedBindings = 5; isb.suggestedBindings = sb;
    CHK(xrSuggestInteractionProfileBindings(inst, &isb));
    XrSessionActionSetsAttachInfo att{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO}; att.countActionSets = 1; att.actionSets = &set; CHK(xrAttachSessionActionSets(ses, &att));

    XrReferenceSpaceCreateInfo rsi{XR_TYPE_REFERENCE_SPACE_CREATE_INFO}; rsi.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE; rsi.poseInReferenceSpace.orientation.w = 1;
    XrSpace stage; CHK(xrCreateReferenceSpace(ses, &rsi, &stage));
    XrActionSpaceCreateInfo asci{XR_TYPE_ACTION_SPACE_CREATE_INFO}; asci.action = poseA; asci.subactionPath = hands[1]; asci.poseInActionSpace.orientation.w = 1;
    XrSpace rightHand; CHK(xrCreateActionSpace(ses, &asci, &rightHand));

    uint32_t n; XrViewConfigurationView vcv[2]{{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    CHK(xrEnumerateViewConfigurationViews(inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vcv));
    XrSwapchain sc[2]; std::vector<ID3D11RenderTargetView*> rtv[2]; std::vector<ID3D11Texture2D*> tex[2]; std::vector<uint32_t> pat[2];
    for (int e = 0; e < 2; e++) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO}; ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT; ci.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        ci.sampleCount = 1; ci.width = vcv[e].recommendedImageRectWidth; ci.height = vcv[e].recommendedImageRectHeight; ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
        CHK(xrCreateSwapchain(ses, &ci, &sc[e]));
        uint32_t ic; xrEnumerateSwapchainImages(sc[e], 0, &ic, nullptr);
        std::vector<XrSwapchainImageD3D11KHR> im(ic, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        CHK(xrEnumerateSwapchainImages(sc[e], ic, &ic, (XrSwapchainImageBaseHeader*)im.data()));
        for (auto& i : im) { D3D11_RENDER_TARGET_VIEW_DESC d{DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D11_RTV_DIMENSION_TEXTURE2D}; ID3D11RenderTargetView* v; dev->CreateRenderTargetView(i.texture, &d, &v); rtv[e].push_back(v); tex[e].push_back(i.texture); }
        { uint32_t W = ci.width, H = ci.height; pat[e].resize((size_t)W * H); uint32_t seed = 12345 + e;
          for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
            seed = seed * 1664525u + 1013904223u; int noise = (int)((seed >> 24) & 31) - 16;
            float fx = (float)x / W, fy = (float)y / H, cx = fx - .5f, cy = fy - .5f;
            int r = (int)(80 + 120 * fx), g = (int)(60 + 140 * fy), b = (int)(200 - 120 * fx);
            float zp = 0.5f + 0.5f * sinf((cx * cx + cy * cy) * 9000.f);              // zone plate: every spatial frequency
            int line = (((x / 3 + y / 5) % 24) < 2) ? 70 : 0;                         // thin diagonal lines (text-like edges)
            int blk = ((x / 64 + y / 64) & 1) ? 18 : 0;
            auto cl = [](int v) { return (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
            r = (int)cl(r + noise + line + blk + (int)(zp * 50)); g = (int)cl(g + noise + line / 2 + (int)(zp * 30)); b = (int)cl(b + noise + blk + (int)(zp * 40));
            pat[e][(size_t)y * W + x] = 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r; } }
    }

    bool running = false; int frames = 0, statesSeen = 0; float trig = -1; XrSpaceLocation hl{XR_TYPE_SPACE_LOCATION}; XrView lastView{};
    const int maxFrames = getenv("FRAMES") ? atoi(getenv("FRAMES")) : 240;
    for (int loop = 0; loop < maxFrames * 10 && frames < maxFrames; loop++) {
        sendto(us, (char*)pkt, sizeof pkt, 0, (sockaddr*)&a, sizeof a);
        XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(inst, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                auto st = ((XrEventDataSessionStateChanged*)&ev)->state; statesSeen++;
                if (st == XR_SESSION_STATE_READY) { XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO}; bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; CHK(xrBeginSession(ses, &bi)); running = true; }
            }
            ev = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        if (!running) { Sleep(5); continue; }
        XrFrameState fs{XR_TYPE_FRAME_STATE}; CHK(xrWaitFrame(ses, nullptr, &fs)); CHK(xrBeginFrame(ses, nullptr));
        XrActiveActionSet aas{set}; XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO}; si.countActiveActionSets = 1; si.activeActionSets = &aas; CHK(xrSyncActions(ses, &si));
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO}; gi.action = fire; gi.subactionPath = hands[1]; XrActionStateFloat fsf{XR_TYPE_ACTION_STATE_FLOAT}; xrGetActionStateFloat(ses, &gi, &fsf); trig = fsf.currentState;
        xrLocateSpace(rightHand, stage, fs.predictedDisplayTime, &hl);
        XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO}; vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; vli.displayTime = fs.predictedDisplayTime; vli.space = stage;
        XrViewState vs{XR_TYPE_VIEW_STATE}; XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; CHK(xrLocateViews(ses, &vli, &vs, 2, &n, views)); lastView = views[0];
        XrCompositionLayerProjectionView pv[2];
        for (int e = 0; e < 2; e++) {
            uint32_t idx; CHK(xrAcquireSwapchainImage(sc[e], nullptr, &idx)); XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi.timeout = XR_INFINITE_DURATION; CHK(xrWaitSwapchainImage(sc[e], &wi));
            if (getenv("PATTERN")) ctx->UpdateSubresource(tex[e][idx], 0, nullptr, pat[e].data(), vcv[e].recommendedImageRectWidth * 4, 0);
            else { float c[4] = {e ? 0.f : 1.f, 0.1f * (frames % 10), e ? 1.f : 0.f, 1}; ctx->ClearRenderTargetView(rtv[e][idx], c); }
            CHK(xrReleaseSwapchainImage(sc[e], nullptr));
            pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}; pv[e].pose = views[e].pose; pv[e].fov = views[e].fov; pv[e].subImage.swapchain = sc[e];
            pv[e].subImage.imageRect = {{0, 0}, {(int32_t)vcv[e].recommendedImageRectWidth, (int32_t)vcv[e].recommendedImageRectHeight}};
        }
        XrCompositionLayerProjection lp{XR_TYPE_COMPOSITION_LAYER_PROJECTION}; lp.space = stage; lp.viewCount = 2; lp.views = pv;
        const XrCompositionLayerBaseHeader* layers[] = {(XrCompositionLayerBaseHeader*)&lp};
        XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO}; fe.displayTime = fs.predictedDisplayTime; fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE; fe.layerCount = 1; fe.layers = layers;
        CHK(xrEndFrame(ses, &fe)); frames++;
        if (frames % 60 == 0) { XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO}; hi.action = buzzA; XrHapticVibration vb{XR_TYPE_HAPTIC_VIBRATION}; vb.amplitude = 0.8f; vb.duration = 50000000; vb.frequency = XR_FREQUENCY_UNSPECIFIED; xrApplyHapticFeedback(ses, &hi, (XrHapticBaseHeader*)&vb); }
    }
    printf("frames=%d states=%d\n", frames, statesSeen);
    printf("left eye pos=(%.3f,%.3f,%.3f) fovL=%.2f fovU=%.2f\n", lastView.pose.position.x, lastView.pose.position.y, lastView.pose.position.z, lastView.fov.angleLeft, lastView.fov.angleUp);
    printf("right hand=(%.2f,%.2f,%.2f) flags=%llx trigger=%.2f\n", hl.pose.position.x, hl.pose.position.y, hl.pose.position.z, (unsigned long long)hl.locationFlags, trig);
    printf("mirror window: %s\n", FindWindowA("ArcLinkMirror", nullptr) ? "present" : "MISSING");
    if (getenv("HOLD")) Sleep(atoi(getenv("HOLD")));
    CHK(xrRequestExitSession(ses)); CHK(xrEndSession(ses)); CHK(xrDestroySession(ses)); CHK(xrDestroyInstance(inst));
    printf(fails ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    return fails;
}
