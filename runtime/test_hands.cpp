// Regression test: pose actions with no subaction path, with spaces created before the action sets are attached
// (what OpenComposite does for SteamVR games). Each hand's space must follow its own controller.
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
#include <cstring>

static int portShift() { const char* e = getenv("ARCLINK_PORT_SHIFT"); return e ? atoi(e) : 0; }   // tests run beside the real ArcLink
static PFN_xrGetInstanceProcAddr gipa;
static XrInstance inst = XR_NULL_HANDLE;
template <class T> T fn(const char* n) { PFN_xrVoidFunction f = nullptr; gipa(inst, n, &f); return (T)f; }
#define FN(n) auto n = fn<PFN_##n>(#n)
#define CHK(x) do { XrResult r_ = (x); if (XR_FAILED(r_)) { printf("FAIL %s -> %d\n", #x, r_); return 1; } } while (0)

int main() {
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    SOCKET us = socket(AF_INET, SOCK_DGRAM, 0); sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((u_short)(9944 + portShift())); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    // left hand at x = -0.2, right hand at x = +0.2
    float pkt[44] = {0, 1.7f, 0, 0, 0, 0, 1, -1.0f, 0.9f, 0.9f, -1.1f, 0.064f,
                     -0.2f, 1.2f, -0.3f, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1,
                     0.2f, 1.2f, -0.3f, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1};

    HMODULE dll = LoadLibraryA("arclink_xr.dll"); if (!dll) { printf("cannot load dll\n"); return 1; }
    auto neg = (PFN_xrNegotiateLoaderRuntimeInterface)GetProcAddress(dll, "xrNegotiateLoaderRuntimeInterface");
    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION, sizeof li, 1, 1, XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 1, 0xffffffff)};
    XrNegotiateRuntimeRequest rr{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, XR_RUNTIME_INFO_STRUCT_VERSION, sizeof rr};
    CHK(neg(&li, &rr)); gipa = rr.getInstanceProcAddr;

    FN(xrCreateInstance);
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO}; strcpy(ici.applicationInfo.applicationName, "Hands Test"); ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    CHK(xrCreateInstance(&ici, &inst));
    FN(xrCreateSession); FN(xrStringToPath); FN(xrCreateActionSet); FN(xrCreateAction); FN(xrCreateActionSpace); FN(xrCreateReferenceSpace);
    FN(xrSuggestInteractionProfileBindings); FN(xrAttachSessionActionSets); FN(xrLocateSpace);

    ID3D11Device* dev = nullptr; if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, nullptr))) { printf("no d3d11\n"); return 1; }
    XrGraphicsBindingD3D11KHR gb{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR}; gb.device = dev;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO}; sci.next = &gb; sci.systemId = 1;
    XrSession sess; CHK(xrCreateSession(inst, &sci, &sess));

    XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO}; strcpy(asi.actionSetName, "s"); XrActionSet set; CHK(xrCreateActionSet(inst, &asi, &set));
    XrAction act[2]; XrSpace sp[2];
    for (int h = 0; h < 2; h++) {
        XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO}; ci.actionType = XR_ACTION_TYPE_POSE_INPUT; strcpy(ci.actionName, h ? "right-pose" : "left-pose");
        CHK(xrCreateAction(set, &ci, &act[h]));
        XrActionSpaceCreateInfo si{XR_TYPE_ACTION_SPACE_CREATE_INFO}; si.action = act[h]; si.poseInActionSpace.orientation.w = 1;
        CHK(xrCreateActionSpace(sess, &si, &sp[h]));   // BEFORE attach
    }
    XrActionSuggestedBinding b[2] = {{act[0]}, {act[1]}};
    CHK(xrStringToPath(inst, "/user/hand/left/input/grip/pose", &b[0].binding));
    CHK(xrStringToPath(inst, "/user/hand/right/input/grip/pose", &b[1].binding));
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING}; CHK(xrStringToPath(inst, "/interaction_profiles/oculus/touch_controller", &sb.interactionProfile));
    sb.countSuggestedBindings = 2; sb.suggestedBindings = b; CHK(xrSuggestInteractionProfileBindings(inst, &sb));
    XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO}; at.countActionSets = 1; at.actionSets = &set; CHK(xrAttachSessionActionSets(sess, &at));

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO}; rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE; rs.poseInReferenceSpace.orientation.w = 1;
    XrSpace stage; CHK(xrCreateReferenceSpace(sess, &rs, &stage));
    for (int i = 0; i < 20; i++) { sendto(us, (const char*)pkt, sizeof pkt, 0, (sockaddr*)&a, sizeof a); Sleep(10); }

    int fails = 0;
    for (int h = 0; h < 2; h++) {
        XrSpaceLocation l{XR_TYPE_SPACE_LOCATION}; CHK(xrLocateSpace(sp[h], stage, 1, &l));
        float want = h ? 0.2f : -0.2f; bool ok = l.pose.position.x > want - 0.01f && l.pose.position.x < want + 0.01f;
        printf("%s %s hand: x = %.2f (want %.2f)\n", ok ? "PASS" : "FAIL", h ? "right" : "left", l.pose.position.x, want);
        fails += !ok;
    }
    // right hand moving at 1 m/s: games (jumping, climbing, throwing) need the velocity
    for (int i = 0; i < 40; i++) { pkt[28] = 0.2f + 0.01f * i; sendto(us, (const char*)pkt, sizeof pkt, 0, (sockaddr*)&a, sizeof a); Sleep(10); }
    XrSpaceVelocity v{XR_TYPE_SPACE_VELOCITY}; XrSpaceLocation l{XR_TYPE_SPACE_LOCATION}; l.next = &v; CHK(xrLocateSpace(sp[1], stage, 1, &l));
    bool ok = (v.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) && v.linearVelocity.x > 0.4f && v.linearVelocity.x < 1.1f;   // Sleep(10) is 10-16 ms
    printf("%s right hand velocity: x = %.2f m/s\n", ok ? "PASS" : "FAIL", (v.velocityFlags & 1) ? v.linearVelocity.x : 0.f);
    return fails + !ok;
}
