// Smoke tests of the OpenXR path (M8.1) without a headset, a runtime or OpenComposite.
//   RunXrLayer:   the proxy DLL as an OpenXR API layer between a fake loader (this file) and a fake runtime: the
//                 negotiation, the added extension, the gaze set added to attach and sync, the layer's own sync when the
//                 "application" stops syncing, the gaze direction from xrLocateSpace, two sessions in a row.
//   RunOpenXrPath: [runtime] path=openxr with the Valve DLL standing in for OpenComposite: the backend path, the
//                 process environment for the loader (layer path and name; the runtime untouched) and the shipped
//                 layer manifest.
//   RunXrFramegen: the proxy DLL with [framegen] mode=repeat as an OpenXR API layer over a fake runtime with swapchains
//                 (framegen_fake_d3d.h), with OpenComposite's session restart in the middle.

#include "xr_smoke.h"

#include "framegen_fake_d3d.h"

#include <windows.h>

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

// ---------------------------------------------------------------- fake runtime

template <class H>
H MakeHandle(uintptr_t v) {
    return reinterpret_cast<H>(v);
}

struct Fake {
    std::vector<std::string> instanceExts;
    std::map<std::string, XrPath> paths;
    std::map<XrPath, std::string> names;
    std::vector<std::string> actionSets, actions;
    std::vector<std::string> suggestedProfiles;
    uint64_t nextHandle = 0x1000;
    XrSession session = XR_NULL_HANDLE;
    bool attached = false;
    uint32_t attachSets = 0;
    bool attachHadOurs = false;
    int syncs = 0, syncsWithOurs = 0;
    bool noGaze = false;  // no eye tracking extension
    // A gaze that moves (degrees right), read at the lookup or as of the last sync.
    bool moving = false, latched = false;
    double gazeDeg = 0, latchedDeg = 0;
    std::vector<XrSessionState> events;
    bool lastSyncHadOurs = false;
    int locates = 0, waits = 0, beginFrames = 0, endFrames = 0, spaces = 0;
    XrActionSet ourSet = XR_NULL_HANDLE;  // the set named "ams2qvfr-gaze"
    bool reversedAxis = false;  // the gaze pose with +Z forward, as Pimax's SteamVR driver reports it
    bool localOnly = false;     // the gaze can be located only against LOCAL
    XrSpace gazeSpace = XR_NULL_HANDLE, viewSpace = XR_NULL_HANDLE, localSpace = XR_NULL_HANDLE;
    int layerEnumerations = 0;  // xrEnumerateInstanceExtensionProperties asked of the layer below ours
} g_f;

XrResult XRAPI_CALL FEnumerateExt(const char*, uint32_t cap, uint32_t* count, XrExtensionProperties* props) {
    static const char* exts[] = {"XR_KHR_D3D11_enable", XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME};
    *count = g_f.noGaze ? 1 : 2;
    if (cap == 0) return XR_SUCCESS;
    if (cap < *count) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < *count; ++i) {
        strcpy_s(props[i].extensionName, exts[i]);
        props[i].extensionVersion = 1;
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FCreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo*,
                                            XrInstance* instance) {
    g_f.instanceExts.clear();
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) g_f.instanceExts.push_back(info->enabledExtensionNames[i]);
    *instance = MakeHandle<XrInstance>(g_f.nextHandle++);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FDestroyInstance(XrInstance) { return XR_SUCCESS; }

XrResult XRAPI_CALL FGetInstanceProperties(XrInstance, XrInstanceProperties* p) {
    strcpy_s(p->runtimeName, "Fake runtime");
    p->runtimeVersion = XR_MAKE_VERSION(1, 2, 3);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FGetSystem(XrInstance, const XrSystemGetInfo*, XrSystemId* id) {
    *id = 7;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FGetSystemProperties(XrInstance, XrSystemId, XrSystemProperties* p) {
    strcpy_s(p->systemName, "Fake HMD");
    for (auto* n = static_cast<XrBaseOutStructure*>(p->next); n; n = n->next)
        if (n->type == XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT)
            reinterpret_cast<XrSystemEyeGazeInteractionPropertiesEXT*>(n)->supportsEyeGazeInteraction = XR_TRUE;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FCreateSession(XrInstance, const XrSessionCreateInfo*, XrSession* s) {
    *s = g_f.session = MakeHandle<XrSession>(g_f.nextHandle++);
    g_f.attached = false;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FDestroySession(XrSession) {
    g_f.session = XR_NULL_HANDLE;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FBeginSession(XrSession, const XrSessionBeginInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL FEndSession(XrSession) { return XR_SUCCESS; }
XrResult XRAPI_CALL FRequestExitSession(XrSession) { return XR_SUCCESS; }

XrResult XRAPI_CALL FStringToPath(XrInstance, const char* s, XrPath* p) {
    auto it = g_f.paths.find(s);
    if (it == g_f.paths.end()) {
        XrPath np = g_f.paths.size() + 1;
        it = g_f.paths.emplace(s, np).first;
        g_f.names[np] = s;
    }
    *p = it->second;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FPathToString(XrInstance, XrPath p, uint32_t cap, uint32_t* n, char* buf) {
    const std::string& s = g_f.names[p];
    *n = (uint32_t)s.size() + 1;
    if (cap >= *n) strcpy_s(buf, cap, s.c_str());
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FCreateActionSet(XrInstance, const XrActionSetCreateInfo* i, XrActionSet* s) {
    if (g_f.attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    *s = MakeHandle<XrActionSet>(g_f.nextHandle++);
    g_f.actionSets.push_back(i->actionSetName);
    if (!strcmp(i->actionSetName, "ams2qvfr-gaze")) g_f.ourSet = *s;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FCreateAction(XrActionSet, const XrActionCreateInfo* i, XrAction* a) {
    *a = MakeHandle<XrAction>(g_f.nextHandle++);
    g_f.actions.push_back(i->actionName);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FSuggest(XrInstance, const XrInteractionProfileSuggestedBinding* b) {
    if (g_f.attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    g_f.suggestedProfiles.push_back(g_f.names[b->interactionProfile]);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FAttach(XrSession, const XrSessionActionSetsAttachInfo* i) {
    if (g_f.attached) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    g_f.attached = true;
    g_f.attachSets = i->countActionSets;
    g_f.attachHadOurs = false;
    for (uint32_t k = 0; k < i->countActionSets; ++k) g_f.attachHadOurs |= i->actionSets[k] == g_f.ourSet;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FSync(XrSession, const XrActionsSyncInfo* i) {
    if (!g_f.attached) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    ++g_f.syncs;
    g_f.latchedDeg = g_f.gazeDeg;
    g_f.lastSyncHadOurs = false;
    for (uint32_t k = 0; k < i->countActiveActionSets; ++k)
        g_f.lastSyncHadOurs |= i->activeActionSets[k].actionSet == g_f.ourSet;
    g_f.syncsWithOurs += g_f.lastSyncHadOurs;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FCreateActionSpace(XrSession, const XrActionSpaceCreateInfo*, XrSpace* s) {
    *s = g_f.gazeSpace = MakeHandle<XrSpace>(g_f.nextHandle++);
    ++g_f.spaces;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FCreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo* i, XrSpace* s) {
    *s = MakeHandle<XrSpace>(g_f.nextHandle++);
    (i->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL ? g_f.localSpace : g_f.viewSpace) = *s;
    ++g_f.spaces;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FDestroySpace(XrSpace) {
    --g_f.spaces;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FGetActionStatePose(XrSession, const XrActionStateGetInfo*, XrActionStatePose* st) {
    st->isActive = g_f.lastSyncHadOurs ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
}

// The gaze 10 degrees to the right: a rotation of -10 degrees about +y turns (0, 0, -1) into (sin 10, 0, -cos 10).
// With the reversed axis (Pimax's SteamVR driver: +Z forward, right and up as usual) the same gaze is a pose whose
// -Z is (sin 10, 0, cos 10): a rotation of -170 degrees about +y.
// With localOnly the head is turned 30 degrees left of LOCAL, so the same gaze is 20 degrees left of LOCAL's forward, and
// the runtime has no answer against VIEW.
XrResult XRAPI_CALL FLocateSpace(XrSpace space, XrSpace base, XrTime, XrSpaceLocation* loc) {
    ++g_f.locates;
    double degrees = g_f.reversedAxis ? -170.0 : -10.0;
    if (g_f.moving) degrees = -(g_f.latched ? g_f.latchedDeg : g_f.gazeDeg);
    if (g_f.localOnly) {
        if (base != g_f.localSpace) {
            loc->locationFlags = 0;
            return XR_SUCCESS;
        }
        degrees = space == g_f.viewSpace ? 30.0 : 20.0;
    }
    const double half = degrees * 3.14159265358979 / 180.0 / 2.0;
    loc->pose.orientation = {0.0f, (float)std::sin(half), 0.0f, (float)std::cos(half)};
    loc->pose.position = {0.03f, 0.0f, 0.0f};
    loc->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FWaitFrame(XrSession, const XrFrameWaitInfo*, XrFrameState* st) {
    ++g_f.waits;
    st->predictedDisplayTime = 1000000000LL + g_f.waits * 13888889LL;
    st->predictedDisplayPeriod = 13888889LL;
    st->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FBeginFrame(XrSession, const XrFrameBeginInfo*) {
    ++g_f.beginFrames;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FEndFrame(XrSession, const XrFrameEndInfo*) {
    ++g_f.endFrames;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FPollEvent(XrInstance, XrEventDataBuffer* ev) {
    if (g_f.events.empty()) return XR_EVENT_UNAVAILABLE;
    XrEventDataSessionStateChanged e{XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED};
    e.session = g_f.session;
    e.state = g_f.events.front();
    g_f.events.erase(g_f.events.begin());
    memcpy(ev, &e, sizeof(e));
    return XR_SUCCESS;
}

XrResult XRAPI_CALL FDestroyActionSet(XrActionSet) { return XR_SUCCESS; }

XrResult XRAPI_CALL FGipa(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
    static const std::map<std::string, PFN_xrVoidFunction> table = {
        {"xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction)FEnumerateExt},
        {"xrDestroyInstance", (PFN_xrVoidFunction)FDestroyInstance},
        {"xrGetInstanceProperties", (PFN_xrVoidFunction)FGetInstanceProperties},
        {"xrGetSystem", (PFN_xrVoidFunction)FGetSystem},
        {"xrGetSystemProperties", (PFN_xrVoidFunction)FGetSystemProperties},
        {"xrCreateSession", (PFN_xrVoidFunction)FCreateSession},
        {"xrDestroySession", (PFN_xrVoidFunction)FDestroySession},
        {"xrBeginSession", (PFN_xrVoidFunction)FBeginSession},
        {"xrEndSession", (PFN_xrVoidFunction)FEndSession},
        {"xrRequestExitSession", (PFN_xrVoidFunction)FRequestExitSession},
        {"xrStringToPath", (PFN_xrVoidFunction)FStringToPath},
        {"xrPathToString", (PFN_xrVoidFunction)FPathToString},
        {"xrCreateActionSet", (PFN_xrVoidFunction)FCreateActionSet},
        {"xrDestroyActionSet", (PFN_xrVoidFunction)FDestroyActionSet},
        {"xrCreateAction", (PFN_xrVoidFunction)FCreateAction},
        {"xrSuggestInteractionProfileBindings", (PFN_xrVoidFunction)FSuggest},
        {"xrAttachSessionActionSets", (PFN_xrVoidFunction)FAttach},
        {"xrSyncActions", (PFN_xrVoidFunction)FSync},
        {"xrCreateActionSpace", (PFN_xrVoidFunction)FCreateActionSpace},
        {"xrCreateReferenceSpace", (PFN_xrVoidFunction)FCreateReferenceSpace},
        {"xrDestroySpace", (PFN_xrVoidFunction)FDestroySpace},
        {"xrGetActionStatePose", (PFN_xrVoidFunction)FGetActionStatePose},
        {"xrLocateSpace", (PFN_xrVoidFunction)FLocateSpace},
        {"xrWaitFrame", (PFN_xrVoidFunction)FWaitFrame},
        {"xrBeginFrame", (PFN_xrVoidFunction)FBeginFrame},
        {"xrEndFrame", (PFN_xrVoidFunction)FEndFrame},
        {"xrPollEvent", (PFN_xrVoidFunction)FPollEvent},
    };
    auto it = table.find(name);
    if (it == table.end()) {
        *fn = nullptr;
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    *fn = it->second;
    return XR_SUCCESS;
}

// A layer between ours and the runtime: it passes everything on but cannot list extensions before it has an instance
// (the case of a layer that resolves the next function only in xrCreateInstance).
XrResult XRAPI_CALL FLayerGipa(XrInstance instance, const char* name, PFN_xrVoidFunction* fn) {
    if (instance == XR_NULL_HANDLE && !strcmp(name, "xrEnumerateInstanceExtensionProperties")) {
        ++g_f.layerEnumerations;
        *fn = nullptr;
        return XR_ERROR_RUNTIME_FAILURE;
    }
    return FGipa(instance, name, fn);
}

// ---------------------------------------------------------------- helpers

int g_failures = 0;

void Check(bool ok, const char* what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

std::string ReadNewestLog(const fs::path& dir) {
    fs::path newest;
    fs::file_time_type t{};
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == L".log" && (newest.empty() || e.last_write_time() > t)) {
            newest = e.path();
            t = e.last_write_time();
        }
    std::ifstream f(newest, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

template <class T>
T Fn(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, const char* name) {
    PFN_xrVoidFunction f = nullptr;
    gipa(inst, name, &f);
    return reinterpret_cast<T>(f);
}

std::wstring Env(const wchar_t* name) {
    wchar_t buf[4096];
    DWORD n = GetEnvironmentVariableW(name, buf, 4096);
    return n > 0 && n < 4096 ? std::wstring(buf, n) : std::wstring();
}

// OpenComposite as in AMS2: it reads no input, only syncs its query for controllers twice a frame.
struct QueryRun {
    PFN_xrGetInstanceProcAddr gipa;
    XrInstance inst;
    XrActiveActionSet active[2] = {};
    XrActionsSyncInfo info{XR_TYPE_ACTIONS_SYNC_INFO};
    XrSession s = XR_NULL_HANDLE;
    int frames = 0, badAnswers = 0;
    ULONGLONG t0 = GetTickCount64();

    QueryRun(PFN_xrGetInstanceProcAddr g, XrInstance i, XrActionSet querySet) : gipa(g), inst(i) {
        active[0] = {querySet, 101};
        active[1] = {querySet, 102};
        info.countActiveActionSets = 2;
        info.activeActionSets = active;
        XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
        Fn<PFN_xrCreateSession>(gipa, inst, "xrCreateSession")(inst, &sci, &s);
        XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        ai.countActionSets = 1;
        ai.actionSets = &querySet;
        Fn<PFN_xrAttachSessionActionSets>(gipa, inst, "xrAttachSessionActionSets")(s, &ai);
        Query();
    }
    ~QueryRun() { Fn<PFN_xrDestroySession>(gipa, inst, "xrDestroySession")(s); }

    void Query() { badAnswers += Fn<PFN_xrSyncActions>(gipa, inst, "xrSyncActions")(s, &info) != XR_SUCCESS; }
    void State(XrSessionState state) {
        g_f.events = {state};
        XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
        Fn<PFN_xrPollEvent>(gipa, inst, "xrPollEvent")(inst, &ev);
    }
    // The eyes jump every 330 ms.
    void Frames(int ms) {
        static const double kDeg[] = {0, 12, -9, 5, 21, -15, 8};
        auto wait = Fn<PFN_xrWaitFrame>(gipa, inst, "xrWaitFrame");
        for (const ULONGLONG until = GetTickCount64() + ms; GetTickCount64() < until; ++frames) {
            g_f.gazeDeg = kDeg[(GetTickCount64() - t0) / 330 % 7];
            XrFrameState st{XR_TYPE_FRAME_STATE};
            wait(s, nullptr, &st);
            Query();
            Query();
            Sleep(8);
        }
    }
};

void RunQueries(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, XrActionSet querySet, const fs::path& home) {
    auto log = [&] { return ReadNewestLog(home / L"logs"); };
    g_f.reversedAxis = g_f.localOnly = false;
    g_f.moving = true;
    {
        printf(" OpenComposite only looks for controllers, a runtime with a fresh gaze\n");
        g_f.latched = false;
        int syncs = g_f.syncs;
        QueryRun run(gipa, inst, querySet);
        Check(g_f.syncs - syncs == 1 && g_f.lastSyncHadOurs, "the first query reaches the runtime, with the gaze set");
        syncs = g_f.syncs;
        run.Frames(1000);
        Check(g_f.syncs - syncs == run.frames, "then one sync a frame, the layer's, for OpenComposite's two");
        run.Frames(7500);
        Check(log().find("the runtime's gaze is fresh without xrSyncActions") != std::string::npos,
              "the layer finds the gaze fresh");
        syncs = g_f.syncs;
        run.Frames(3000);
        printf("  %d syncs in 3 s\n", g_f.syncs - syncs);
        Check(g_f.syncs - syncs >= 2 && g_f.syncs - syncs <= 4 && g_f.lastSyncHadOurs, "then one a second");
        syncs = g_f.syncs;
        run.State(XR_SESSION_STATE_FOCUSED);
        run.Frames(1);
        Check(g_f.syncs - syncs == 1, "a change of the session's state: synced in the next frame");
        g_f.latched = true;
        run.Frames(5000);
        Check(log().find("the gaze jumped at the last syncs") != std::string::npos,
              "the runtime's gaze latches from then on: noticed");
        syncs = g_f.syncs;
        const int frames = run.frames;
        run.Frames(300);
        Check(g_f.syncs - syncs == run.frames - frames, "... and every frame syncs again");
        Check(run.badAnswers == 0, "every query was answered with XR_SUCCESS");
    }
    {
        printf(" the same on a runtime that latches the gaze\n");
        const int syncs = g_f.syncs;
        QueryRun run(gipa, inst, querySet);
        run.Frames(8500);
        Check(log().find("the runtime's gaze is the one of the last xrSyncActions") != std::string::npos,
              "the layer finds the gaze latched");
        Check(g_f.syncs - syncs == run.frames + 1, "one sync in every frame, after its xrWaitFrame");
    }
    g_f.moving = g_f.latched = false;
}

}  // namespace

int RunXrLayer(const fs::path& dll, const fs::path& home) {
    printf("OpenXR layer with a fake loader and runtime (%ls)\n", dll.c_str());
    HMODULE m = LoadLibraryW(dll.c_str());
    if (!m) {
        printf("Cannot load the proxy (error %lu)\n", GetLastError());
        return 1;
    }
    auto negotiate = (PFN_xrNegotiateLoaderApiLayerInterface)GetProcAddress(m, "xrNegotiateLoaderApiLayerInterface");
    Check(negotiate != nullptr, "the proxy exports xrNegotiateLoaderApiLayerInterface");
    if (!negotiate) return 1;

    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                             sizeof(XrNegotiateLoaderInfo)};
    li.minInterfaceVersion = 1;
    li.maxInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    li.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
    li.maxApiVersion = XR_MAKE_VERSION(1, 0x3ff, 0xfff);
    XrNegotiateApiLayerRequest req{XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, XR_API_LAYER_INFO_STRUCT_VERSION,
                                   sizeof(XrNegotiateApiLayerRequest)};
    Check(negotiate(&li, "XR_APILAYER_other", &req) != XR_SUCCESS, "negotiation refuses another layer name");
    XrResult r = negotiate(&li, "XR_APILAYER_AMS2QVFR_eye_gaze", &req);
    Check(r == XR_SUCCESS && req.getInstanceProcAddr && req.createApiLayerInstance, "negotiation with our name");
    if (r != XR_SUCCESS) return 1;
    PFN_xrGetInstanceProcAddr gipa = req.getInstanceProcAddr;

    // As the loader links them: our entry points at the layer below, whose entry points at the runtime.
    XrApiLayerNextInfo below{XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION,
                             sizeof(XrApiLayerNextInfo)};
    strcpy_s(below.layerName, "XR_APILAYER_fake_gaze");
    below.nextGetInstanceProcAddr = FGipa;
    below.nextCreateApiLayerInstance = FCreateApiLayerInstance;
    XrApiLayerNextInfo next{XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION,
                            sizeof(XrApiLayerNextInfo)};
    strcpy_s(next.layerName, "XR_APILAYER_AMS2QVFR_eye_gaze");
    next.next = &below;
    next.nextGetInstanceProcAddr = FLayerGipa;
    next.nextCreateApiLayerInstance = FCreateApiLayerInstance;
    XrApiLayerCreateInfo lci{XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO, XR_API_LAYER_CREATE_INFO_STRUCT_VERSION,
                             sizeof(XrApiLayerCreateInfo)};
    lci.nextInfo = &next;
    const char* appExts[] = {"XR_KHR_D3D11_enable"};
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ci.applicationInfo.applicationName, "smoke (as OpenComposite)");
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ci.enabledExtensionCount = 1;
    ci.enabledExtensionNames = appExts;
    XrInstance inst = XR_NULL_HANDLE;
    r = req.createApiLayerInstance(&ci, &lci, &inst);
    Check(r == XR_SUCCESS && inst != XR_NULL_HANDLE, "xrCreateApiLayerInstance through the layer");
    bool gazeExt = false;
    for (auto& e : g_f.instanceExts) gazeExt |= e == XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME;
    Check(g_f.instanceExts.size() == 2 && gazeExt, "the runtime got the application's extension plus eye gaze");
    Check(g_f.layerEnumerations == 0, "the runtime's extensions are read past the layer below ours");
    Check(g_f.actionSets.empty() && g_f.suggestedProfiles.empty(),
          "no action set or binding of the layer at instance creation (they wait for the first attach)");

    auto createSession = Fn<PFN_xrCreateSession>(gipa, inst, "xrCreateSession");
    auto destroySession = Fn<PFN_xrDestroySession>(gipa, inst, "xrDestroySession");
    auto attach = Fn<PFN_xrAttachSessionActionSets>(gipa, inst, "xrAttachSessionActionSets");
    auto sync = Fn<PFN_xrSyncActions>(gipa, inst, "xrSyncActions");
    auto waitFrame = Fn<PFN_xrWaitFrame>(gipa, inst, "xrWaitFrame");
    auto beginFrame = Fn<PFN_xrBeginFrame>(gipa, inst, "xrBeginFrame");
    auto endFrame = Fn<PFN_xrEndFrame>(gipa, inst, "xrEndFrame");
    auto getSystem = Fn<PFN_xrGetSystem>(gipa, inst, "xrGetSystem");
    auto createActionSet = Fn<PFN_xrCreateActionSet>(gipa, inst, "xrCreateActionSet");
    auto destroyInstance = Fn<PFN_xrDestroyInstance>(gipa, inst, "xrDestroyInstance");
    auto statePose = Fn<PFN_xrGetActionStatePose>(gipa, inst, "xrGetActionStatePose");
    Check(waitFrame && (void*)waitFrame != (void*)FWaitFrame && (void*)sync != (void*)FSync,
          "xrWaitFrame and xrSyncActions are the layer's hooks");
    Check((void*)statePose == (void*)FGetActionStatePose, "a function the layer does not hook goes straight to the runtime");

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys = 0;
    getSystem(inst, &sgi, &sys);

    // The "application" (OpenComposite): its own action set, a session, attach, then frames.
    XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(asi.actionSetName, "opencomposite-internal-info-set");
    strcpy_s(asi.localizedActionSetName, "OC");
    XrActionSet appSet = XR_NULL_HANDLE;
    createActionSet(inst, &asi, &appSet);
    XrActionSet inputSet = XR_NULL_HANDLE;  // a game with input of its own
    strcpy_s(asi.actionSetName, "game-input");
    createActionSet(inst, &asi, &inputSet);
    auto suggest = Fn<PFN_xrSuggestInteractionProfileBindings>(gipa, inst, "xrSuggestInteractionProfileBindings");
    XrPath hpProfile = XR_NULL_PATH, xClick = XR_NULL_PATH;
    FStringToPath(inst, "/interaction_profiles/hp/mixed_reality_controller", &hpProfile);
    FStringToPath(inst, "/user/hand/left/input/x/click", &xClick);
    XrActionSuggestedBinding appBinding{MakeHandle<XrAction>(0x99), xClick};
    XrInteractionProfileSuggestedBinding appSuggest{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    appSuggest.interactionProfile = hpProfile;
    appSuggest.countSuggestedBindings = 1;
    appSuggest.suggestedBindings = &appBinding;
    Check(suggest(inst, &appSuggest) == XR_SUCCESS && g_f.suggestedProfiles.size() == 1,
          "the application's suggestion passes through before any of the layer's");

    for (int sessionNo = 1; sessionNo <= 3; ++sessionNo) {
        printf(" session %d\n", sessionNo);
        g_f.reversedAxis = sessionNo == 2;  // the second session: a runtime with the opposite axis convention
        g_f.localOnly = sessionNo == 3;     // the third: a gaze provider that answers only against LOCAL
        XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
        sci.systemId = sys;
        XrSession s = XR_NULL_HANDLE;
        createSession(inst, &sci, &s);
        XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        ai.countActionSets = 1;
        ai.actionSets = &appSet;
        r = attach(s, &ai);
        Check(r == XR_SUCCESS && g_f.attachSets == 2 && g_f.attachHadOurs, "attach: the runtime got the gaze set as well");
        if (sessionNo == 1)
            Check(g_f.actionSets.size() == 3 && g_f.actions.size() == 1 && g_f.suggestedProfiles.size() == 2 &&
                      g_f.suggestedProfiles[1] == "/interaction_profiles/ext/eye_gaze_interaction",
                  "gaze set, action and eye gaze binding created in the first attach, after the application's");
        else
            Check(g_f.actionSets.size() == 3 && g_f.suggestedProfiles.size() == 2,
                  "the second session reuses the instance's gaze set and binding");

        const int syncs0 = g_f.syncs, withOurs0 = g_f.syncsWithOurs, locates0 = g_f.locates;
        XrActiveActionSet active{inputSet, XR_NULL_PATH};
        XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
        si.countActiveActionSets = 1;
        si.activeActionSets = &active;
        XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                     {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        for (auto& v : views) {
            v.fov = {-0.9f, 0.9f, 0.8f, -0.8f};
            v.subImage.imageRect.extent = {3024, 2536};
        }
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        proj.viewCount = 2;
        proj.views = views;
        XrCompositionLayerQuad quadLayer{XR_TYPE_COMPOSITION_LAYER_QUAD};
        quadLayer.size = {1.0f, 0.5f};
        const XrCompositionLayerBaseHeader* layers[2] = {(const XrCompositionLayerBaseHeader*)&proj,
                                                         (const XrCompositionLayerBaseHeader*)&quadLayer};
        XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
        fe.layerCount = 2;
        fe.layers = layers;
        const int waits0 = g_f.waits, begins0 = g_f.beginFrames, ends0 = g_f.endFrames;
        for (int i = 0; i < 5; ++i) {
            XrFrameState st{XR_TYPE_FRAME_STATE};
            sync(s, &si);
            waitFrame(s, nullptr, &st);
            beginFrame(s, nullptr);
            endFrame(s, &fe);
        }
        Check(g_f.waits - waits0 == 5 && g_f.beginFrames - begins0 == 5 && g_f.endFrames - ends0 == 5,
              "frame generation off (the default): the runtime got the application's 5 frames and no other");
        Check(g_f.syncs - syncs0 == 5 && g_f.syncsWithOurs - withOurs0 == 5,
              "the application's 5 xrSyncActions carried the gaze set, no extra sync");
        Check(g_f.locates - locates0 == (g_f.localOnly ? 15 : 5), "the gaze was located after each of the 5 xrWaitFrame");

        // The application stops syncing: after 50 ms the layer syncs by itself (and keeps the application's set).
        Sleep(80);
        const int syncs1 = g_f.syncs;
        for (int i = 0; i < 3; ++i) {
            XrFrameState st{XR_TYPE_FRAME_STATE};
            waitFrame(s, nullptr, &st);
            Sleep(60);
        }
        Check(g_f.syncs - syncs1 == 3 && g_f.lastSyncHadOurs, "without the application's sync the layer synced each frame");
        destroySession(s);
        Check(g_f.spaces == 0, "all spaces of the session destroyed with it");
    }
    RunQueries(gipa, inst, appSet, home);
    destroyInstance(inst);

    {
        printf(" a runtime without eye tracking\n");
        g_f.noGaze = true;
        g_f.attached = false;
        XrInstance plain = XR_NULL_HANDLE;
        lci.nextInfo = &next;
        req.createApiLayerInstance(&ci, &lci, &plain);
        XrActionSet querySet = XR_NULL_HANDLE;
        strcpy_s(asi.actionSetName, "opencomposite-internal-info-set");
        Fn<PFN_xrCreateActionSet>(gipa, plain, "xrCreateActionSet")(plain, &asi, &querySet);
        int syncs = g_f.syncs;
        QueryRun run(gipa, plain, querySet);
        run.Frames(2500);
        printf("  %d syncs in 2.5 s\n", g_f.syncs - syncs);
        Check(g_f.syncs - syncs >= 2 && g_f.syncs - syncs <= 4 && !g_f.lastSyncHadOurs && run.badAnswers == 0,
              "OpenComposite's query goes through once a second, as it is");
        syncs = g_f.syncs;
        run.State(XR_SESSION_STATE_FOCUSED);
        run.Frames(1);
        Check(g_f.syncs - syncs == 1, "... and at once after a change of the session's state");
    }

    const std::string log = ReadNewestLog(home / L"logs");
    Check(log.find("session 1: first gaze, direction (0.1736, 0.0000, -0.9848)") != std::string::npos,
          "the log has the gaze 10 degrees right: direction (0.1736, 0.0000, -0.9848)");
    Check(log.find("session 1: the gaze pose's -Z points backwards") == std::string::npos &&
              log.find("session 2: the gaze pose's -Z points backwards (0.1736, 0.0000, 0.9848)") != std::string::npos,
          "a gaze pose pointing backwards is noticed only on the reversed axis");
    Check(log.find("session 2: first gaze, direction (0.1736, 0.0000, -0.9848)") != std::string::npos,
          "with the reversed axis the gaze is the same 10 degrees right");
    Check(log.find("session 3: the gaze is located through LOCAL") != std::string::npos &&
              log.find("session 1: the gaze is located through LOCAL") == std::string::npos &&
              log.find("session 3: first gaze, direction (0.1736, 0.0000, -0.9848)") != std::string::npos,
          "a gaze available only against LOCAL gives the same direction relative to the head");
    Check(log.find("layers below the mod's: XR_APILAYER_fake_gaze") != std::string::npos,
          "the log names the layer below ours");
    Check(log.find("gaze sample 0.0 s: 10.0 deg right, 0.0 deg up, position") != std::string::npos &&
              log.find("gaze sample 0.0 s: 10.0 deg right, 0.0 deg up (mirrored in Z)") != std::string::npos,
          "the log has gaze samples on both axes");
    Check(log.find("eye gaze interaction supported yes") != std::string::npos, "the log has the eye gaze system property");
    Check(log.find("2 layers: projection2 quad") != std::string::npos, "the log has the frame layer layout");
    Check(log.find("the layer syncs itself") != std::string::npos, "the log names the layer's own sync");
    printf("%s (%d failures)\n", g_failures ? "OpenXR layer test FAILED" : "OpenXR layer test OK", g_failures);
    return g_failures ? 1 : 0;
}

namespace {

XrResult XRAPI_CALL GEndSession(XrSession) {
    g_fakeXr->frames.EndSession();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL GDestroySession(XrSession s) {
    g_fakeXr->frames.EndSession();
    g_fakeXr->DestroySession();
    return FDestroySession(s);
}

XrResult XRAPI_CALL GGipa(XrInstance instance, const char* name, PFN_xrVoidFunction* fn) {
    static const std::map<std::string, PFN_xrVoidFunction> table = {
        {"xrCreateSession", (PFN_xrVoidFunction)FakeXrCreateSession},
        {"xrWaitFrame", (PFN_xrVoidFunction)FakeXrWait},
        {"xrBeginFrame", (PFN_xrVoidFunction)FakeXrBegin},
        {"xrEndFrame", (PFN_xrVoidFunction)FakeXrEnd},
        {"xrEndSession", (PFN_xrVoidFunction)GEndSession},
        {"xrDestroySession", (PFN_xrVoidFunction)GDestroySession},
        {"xrCreateSwapchain", (PFN_xrVoidFunction)FakeXrCreateSwapchain},
        {"xrDestroySwapchain", (PFN_xrVoidFunction)FakeXrDestroySwapchain},
        {"xrEnumerateSwapchainImages", (PFN_xrVoidFunction)FakeXrImages},
        {"xrAcquireSwapchainImage", (PFN_xrVoidFunction)FakeXrAcquire},
        {"xrWaitSwapchainImage", (PFN_xrVoidFunction)FakeXrWaitImage},
        {"xrReleaseSwapchainImage", (PFN_xrVoidFunction)FakeXrRelease},
    };
    const auto it = table.find(name);
    if (it == table.end()) return FGipa(instance, name, fn);
    *fn = it->second;
    return XR_SUCCESS;
}

}  // namespace

int RunXrFramegen(const fs::path& dll, const fs::path& anyDll, const fs::path& home) {
    printf("Frame generation through the proxy DLL's OpenXR layer (%ls)\n", dll.c_str());
    if (FILE* f = _wfopen((home / L"qvfr.ini").c_str(), L"wb")) {
        fputs("[runtime]\npath=openvr\n[framegen]\nmode=repeat\n[log]\nwarning_box=0\nstats_interval_s=60\n", f);
        fclose(f);
    }
    HMODULE m = LoadLibraryW(dll.c_str());
    auto negotiate = m ? (PFN_xrNegotiateLoaderApiLayerInterface)GetProcAddress(m, "xrNegotiateLoaderApiLayerInterface")
                       : nullptr;
    // The first OpenVR call reads the settings.
    auto errDesc = m ? (const char*(VR_CALLTYPE*)(int))GetProcAddress(m, "VR_GetVRInitErrorAsEnglishDescription") : nullptr;
    Check(negotiate && errDesc, "the proxy loads");
    if (!negotiate || !errDesc) return 1;
    errDesc(0);

    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    Check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr,
                                      &ctx)), "a WARP device for the game");
    if (!dev) return 1;
    FakeXr& xr = *(g_fakeXr = new FakeXr(FakeFrames::kPeriod));
    FakeFrames& rt = xr.frames;
    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                             sizeof(XrNegotiateLoaderInfo)};
    li.minInterfaceVersion = 1;
    li.maxInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    li.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
    li.maxApiVersion = XR_MAKE_VERSION(1, 0x3ff, 0xfff);
    XrNegotiateApiLayerRequest req{XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, XR_API_LAYER_INFO_STRUCT_VERSION,
                                   sizeof(XrNegotiateApiLayerRequest)};
    XrApiLayerNextInfo next{XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION,
                            sizeof(XrApiLayerNextInfo)};
    strcpy_s(next.layerName, "XR_APILAYER_AMS2QVFR_eye_gaze");
    next.nextGetInstanceProcAddr = GGipa;
    next.nextCreateApiLayerInstance = FCreateApiLayerInstance;
    XrApiLayerCreateInfo lci{XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO, XR_API_LAYER_CREATE_INFO_STRUCT_VERSION,
                             sizeof(XrApiLayerCreateInfo)};
    lci.nextInfo = &next;
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ci.applicationInfo.applicationName, "smoke (as OpenComposite)");
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    XrInstance inst = XR_NULL_HANDLE;
    const bool created = negotiate(&li, "XR_APILAYER_AMS2QVFR_eye_gaze", &req) == XR_SUCCESS &&
                         req.createApiLayerInstance(&ci, &lci, &inst) == XR_SUCCESS;
    Check(created, "an instance through the layer");
    if (!created) return 1;
    auto gipa = req.getInstanceProcAddr;
    auto createSession = Fn<PFN_xrCreateSession>(gipa, inst, "xrCreateSession");
    auto beginSession = Fn<PFN_xrBeginSession>(gipa, inst, "xrBeginSession");
    auto endSession = Fn<PFN_xrEndSession>(gipa, inst, "xrEndSession");
    auto destroySession = Fn<PFN_xrDestroySession>(gipa, inst, "xrDestroySession");
    auto destroyInstance = Fn<PFN_xrDestroyInstance>(gipa, inst, "xrDestroyInstance");
    auto createSwapchain = Fn<PFN_xrCreateSwapchain>(gipa, inst, "xrCreateSwapchain");
    auto destroySwapchain = Fn<PFN_xrDestroySwapchain>(gipa, inst, "xrDestroySwapchain");
    auto images = Fn<PFN_xrEnumerateSwapchainImages>(gipa, inst, "xrEnumerateSwapchainImages");
    auto acquire = Fn<PFN_xrAcquireSwapchainImage>(gipa, inst, "xrAcquireSwapchainImage");
    auto waitImage = Fn<PFN_xrWaitSwapchainImage>(gipa, inst, "xrWaitSwapchainImage");
    auto release = Fn<PFN_xrReleaseSwapchainImage>(gipa, inst, "xrReleaseSwapchainImage");
    auto waitFrame = Fn<PFN_xrWaitFrame>(gipa, inst, "xrWaitFrame");
    auto beginFrame = Fn<PFN_xrBeginFrame>(gipa, inst, "xrBeginFrame");
    auto endFrame = Fn<PFN_xrEndFrame>(gipa, inst, "xrEndFrame");

    FakeGame game;
    int errors = 0;
    XrSession s = XR_NULL_HANDLE;
    auto begin = [&] {
        XrFrameState st{XR_TYPE_FRAME_STATE};
        const XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        const XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
        errors += XR_FAILED(waitFrame(s, &wi, &st)) + XR_FAILED(beginFrame(s, &bi));
        game.Next(st.predictedDisplayTime);
    };
    auto draw = [&](XrSwapchain h) {
        uint32_t i = 0;
        const XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        errors += XR_FAILED(acquire(h, nullptr, &i)) + (waitImage(h, &wi) != XR_SUCCESS) + XR_FAILED(release(h, nullptr));
    };
    auto chain = [&](uint32_t size) {
        XrSwapchainCreateInfo i{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        i.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        i.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        i.sampleCount = i.faceCount = i.arraySize = i.mipCount = 1;
        i.width = i.height = size;
        XrSwapchain h = XR_NULL_HANDLE;
        errors += XR_FAILED(createSwapchain(s, &i, &h));
        uint32_t n = 0;
        errors += XR_FAILED(images(h, 0, &n, nullptr));
        std::vector<XrSwapchainImageD3D11KHR> im(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        errors += XR_FAILED(images(h, n, &n, (XrSwapchainImageBaseHeader*)im.data()));
        for (auto& t : im) {
            Microsoft::WRL::ComPtr<ID3D11Device> of;
            t.texture->GetDevice(&of);
            errors += of != dev;
        }
        return h;
    };
    auto frames = [&](int n) {
        for (int i = 0; i < n; ++i) {
            begin();
            draw(game.views[0].subImage.swapchain);
            Work(8);
            errors += XR_FAILED(endFrame(s, &game.info));
        }
    };
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = dev.Get();
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    const XrSessionBeginInfo sbi{XR_TYPE_SESSION_BEGIN_INFO};
    auto start = [&] {
        errors += XR_FAILED(createSession(inst, &sci, &s)) + XR_FAILED(beginSession(s, &sbi));
    };
    // OpenComposite's first session: a frame begun, then the restart on the game's first Submit.
    start();
    begin();
    endSession(s);
    destroySession(s);
    start();
    const bool own = xr.dev && xr.dev != dev;
    for (auto& v : game.views) {
        v.subImage.swapchain = &v == game.views ? chain(64) : game.views[0].subImage.swapchain;
        v.subImage.imageRect.extent = {64, 64};
    }
    game.quad.subImage.swapchain = chain(32);
    game.quad.subImage.imageRect.extent = {32, 32};
    draw(game.quad.subImage.swapchain);
    frames(10);
    size_t from = 0;
    auto shown = [&] {
        std::lock_guard lock(xr.m);
        return xr.shown.size();
    };
    from = shown();
    frames(60);
    bool same = false;
    const int repeats = rt.Repeats(same), taken = (int)(shown() - from);
    Check(rt.violations == 0 && errors == 0 && xr.chainErrors == 0,
          "the runtime saw wait, begin, end in order; no call of the game failed");
    Check(own && repeats >= 50 && taken >= 112 && taken <= 126,
          ("the session on a device of the layer's: " + std::to_string(taken) + " frames sent for 60 of the game, " +
           std::to_string(repeats) + " of all shown twice").c_str());
    const XrSwapchain old = game.quad.subImage.swapchain;
    game.quad.subImage.swapchain = chain(32);
    draw(game.quad.subImage.swapchain);
    destroySwapchain(old);
    const bool kept = xr.destroyed == 0;
    frames(10);
    Check(kept && xr.destroyed == 1 && xr.chainErrors == 0,
          "a swapchain of the shown frame destroyed: it goes once another frame is shown");
    // VectorXR's layer in the process, its own switch off, on and off again. The module looks once a second.
    const fs::path vectorXrDll = home / L"XR_APILAYER_DIENERTECH_VECTORXR.dll", vectorXrSettings = home / L"vectorxr.json";
    auto vectorXrSwitch = [&](bool on) {
        std::ofstream(vectorXrSettings, std::ios::binary)
            << "{\"version\": 3, \"core\": {\"enabled\": " << (on ? "true" : "false") << "}}";
    };
    auto framesFor = [&](int ms) {
        for (const ULONGLONG until = GetTickCount64() + ms; GetTickCount64() < until;) frames(1);
    };
    auto inLog = [&](const char* text) {
        const std::string now = ReadNewestLog(home / L"logs");
        int n = 0;
        for (size_t at = 0; (at = now.find(text, at)) != std::string::npos; ++at) ++n;
        return n;
    };
    const char* const blocked = "Frame generation: off: VectorXR is on";
    const char* const generating = "Frame generation: on, 2x";
    SetEnvironmentVariableW(L"VECTORXR_CONFIG_PATH", vectorXrSettings.c_str());
    vectorXrSwitch(false);
    std::error_code ec;
    fs::copy_file(anyDll, vectorXrDll, fs::copy_options::overwrite_existing, ec);
    const HMODULE vectorXr = LoadLibraryW(vectorXrDll.c_str());
    Check(vectorXr != nullptr, "a stand-in for VectorXR's layer loads");
    framesFor(1300);
    Check(inLog("VectorXR's OpenXR layer is loaded but VectorXR is off") == 1 && inLog(blocked) == 0,
          "VectorXR's layer loaded, VectorXR off in its app: frame generation goes on");
    const int startsBefore = inLog(generating);
    vectorXrSwitch(true);
    framesFor(1300);
    Check(inLog(blocked) == 1, "VectorXR switched on: frame generation stops");
    vectorXrSwitch(false);
    framesFor(1300);
    Check(inLog(blocked) == 1 && inLog(generating) == startsBefore + 1 && rt.violations == 0 && errors == 0,
          "... and off again: it goes on in the same session, the runtime's calls in order");
    if (vectorXr) FreeLibrary(vectorXr);
    SetEnvironmentVariableW(L"VECTORXR_CONFIG_PATH", nullptr);
    {
        std::lock_guard lock(xr.m);
        xr.failCreates = 1;
    }
    XrSwapchainCreateInfo refused{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    refused.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    refused.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    refused.sampleCount = refused.faceCount = refused.arraySize = refused.mipCount = 1;
    refused.width = 48;
    refused.height = 24;
    XrSwapchain none = XR_NULL_HANDLE;
    const XrResult refusal = createSwapchain(s, &refused, &none);
    frames(5);
    Check(refusal == XR_ERROR_RUNTIME_FAILURE && xr.collisions == 0 && errors == 0 &&
              inLog("ERROR: xrCreateSwapchain(48 x 24, format 29) = -2 (XR_ERROR_RUNTIME_FAILURE)") == 1,
          "a swapchain the runtime refuses: the game gets the error, the log too, the frames go on");
    begin();
    endSession(s);
    destroySession(s);
    Check(rt.violations == 0, "the session ended with a frame begun: no wait of the layer's was left in the runtime");
    destroyInstance(inst);
    const std::string log = ReadNewestLog(home / L"logs");
    Check(log.find("Frame generation: on, 2x") != std::string::npos &&
              log.find("Frame generation: the session runs on a device of its own") != std::string::npos,
          "the log has the device and the start");
    Check(log.find("Frame generation, 2x, ") != std::string::npos &&
              log.find("Frame generation, the presenter: ") != std::string::npos && inLog("ERROR:") == 1,
          "... the counters and times at the session's end, no other ERROR");
    printf("%s (%d failures)\n", g_failures ? "Frame generation layer test FAILED" : "Frame generation layer test OK",
           g_failures);
    return g_failures ? 1 : 0;
}

int RunOpenXrPath(const fs::path& dll, const fs::path& home) {
    printf("[runtime] path=openxr with the Valve DLL as the backend (%ls)\n", dll.c_str());
    if (FILE* f = _wfopen((home / L"qvfr.ini").c_str(), L"wb")) {
        // Relative to the proxy's folder; the Valve DLL stands in for OpenComposite.
        fputs("[runtime]\npath=openxr\nopencomposite=qvfr\\openvr\\openvr_api.dll\nopenxr_layer=1\nopenxr_gaze_layers=off\n[proxy]\nwrap=1\n[log]\nwarning_box=0\n", f);
        fclose(f);
    }
    SetEnvironmentVariableW(L"XR_ENABLE_API_LAYERS", L"XR_APILAYER_player_own");
    HMODULE m = LoadLibraryW(dll.c_str());
    if (!m) {
        printf("Cannot load the proxy (error %lu)\n", GetLastError());
        return 1;
    }
    using PresentFn = bool(VR_CALLTYPE*)();
    auto present = (PresentFn)GetProcAddress(m, "VR_IsHmdPresent");
    if (!present) return 1;
    const bool hmd = present();  // the first export call loads the settings and the backend
    printf("  VR_IsHmdPresent = %d (through the backend)\n", hmd);

    // The layer manifest is a shipped file in x64\qvfr\ (here proxy\qvfr\), not one the proxy writes.
    const fs::path layerDir = dll.parent_path() / L"qvfr";
    const std::wstring layerPath = Env(L"XR_API_LAYER_PATH"), enable = Env(L"XR_ENABLE_API_LAYERS"),
                       runtime = Env(L"XR_RUNTIME_JSON");
    printf("  XR_API_LAYER_PATH=%ls\n  XR_ENABLE_API_LAYERS=%ls\n  XR_RUNTIME_JSON=%ls\n", layerPath.c_str(),
           enable.c_str(), runtime.c_str());
    Check(layerPath == layerDir.wstring(), "XR_API_LAYER_PATH is x64\\qvfr (the shipped manifest's folder)");
    Check(enable == L"XR_APILAYER_AMS2QVFR_eye_gaze;XR_APILAYER_player_own",
          "XR_ENABLE_API_LAYERS: our layer first, the player's kept");
    Check(runtime.empty(), "XR_RUNTIME_JSON untouched (the mod never chooses the OpenXR runtime)");

    std::ifstream mf(layerDir / L"XR_APILAYER_AMS2QVFR_eye_gaze.json", std::ios::binary);
    std::stringstream ss;
    ss << mf.rdbuf();
    const std::string manifest = ss.str();
    // The loader resolves a relative library_path against the manifest's folder.
    const std::string key = "\"library_path\": \"";
    const size_t k = manifest.find(key);
    std::string lib;
    for (size_t i = k == std::string::npos ? manifest.size() : k + key.size(); i < manifest.size() && manifest[i] != '"';
         ++i) {
        if (manifest[i] == '\\' && i + 1 < manifest.size()) ++i;
        lib += manifest[i];
    }
    std::error_code ec;
    const fs::path resolved = fs::weakly_canonical(layerDir / lib, ec);
    printf("  manifest library_path \"%s\" -> %ls\n", lib.c_str(), resolved.c_str());
    Check(manifest.find("\"name\": \"XR_APILAYER_AMS2QVFR_eye_gaze\"") != std::string::npos &&
              fs::equivalent(resolved, dll, ec),
          "the manifest names the layer and its relative library_path is the proxy DLL");

    const std::string log = ReadNewestLog(home / L"logs");
    Check(log.find("Backend: ") != std::string::npos && log.find("qvfr\\openvr\\openvr_api.dll") != std::string::npos &&
              log.find("official Valve 0.9.12") != std::string::npos,
          "the log names the backend from opencomposite= (relative to the proxy)");
    Check(log.find("Runtime: OpenXR implicit layer") != std::string::npos ||
              log.find("OpenXR implicit layers in HKLM: none") != std::string::npos,
          "the log lists the OpenXR implicit layers");
    printf("%s (%d failures)\n", g_failures ? "path=openxr test FAILED" : "path=openxr test OK", g_failures);
    return g_failures ? 1 : 0;
}

namespace {

std::string Utf8(const std::wstring& text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), out.data(), n, nullptr, nullptr);
    return out;
}

bool Has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// One case of --passthrough, in this process:
//   launcher  SIM_QVFR_INI set: the backend is opencomposite= (the stand-in) though path=openvr, VR_Init and the other
//             exports hand out the backend's own interfaces, no OpenXR layer is set up, VR_Shutdown reaches the backend
//   steam     no SIM_QVFR_INI: path=openvr's Valve DLL, the export says the proxy renders
//   missing   SIM_QVFR_INI set, opencomposite= names no file: the Valve DLL and an ERROR line
int PassthroughCase(const fs::path& dll, const fs::path& fake, const fs::path& smokeHome, const std::string& name) {
    printf("case %s\n", name.c_str());
    const bool launcher = name == "launcher", missing = name == "missing";
    if (!launcher && !missing && name != "steam") {
        printf("  unknown case\n");
        return 2;
    }
    // A folder of its own: the log's name has the start's second, which the cases share.
    const fs::path home = smokeHome / (L"passthrough_" + std::wstring(name.begin(), name.end()));
    std::error_code ec;
    fs::remove_all(home, ec);
    fs::create_directories(home, ec);
    SetEnvironmentVariableW(L"QVFR_HOME", home.c_str());
    const fs::path oc = missing ? home / L"no_opencomposite" / L"openvr_api.dll" : fake;
    if (FILE* f = _wfopen((home / L"qvfr.ini").c_str(), L"wb")) {
        fprintf(f, "[runtime]\npath=openvr\nopencomposite=%s\nopenxr_layer=1\n[log]\nwarning_box=0\n",
                Utf8(oc.wstring()).c_str());
        fclose(f);
    }
    SetEnvironmentVariableW(L"SIM_QVFR_INI", name == "steam" ? nullptr : L"C:\\sim-qvfr\\sim-qvfr.ini");
    SetEnvironmentVariableW(L"XR_API_LAYER_PATH", nullptr);
    SetEnvironmentVariableW(L"XR_ENABLE_API_LAYERS", nullptr);

    HMODULE m = LoadLibraryW(dll.c_str());
    if (!m) {
        printf("  cannot load the proxy (error %lu)\n", GetLastError());
        return 1;
    }
    using ModeFn = int (*)();
    const auto mode = (ModeFn)GetProcAddress(m, "ams2_qvfr_proxy_mode");
    Check(mode && mode() == (name == "steam" ? 0 : 1),
          name == "steam" ? "ams2_qvfr_proxy_mode: 0 (renders)" : "ams2_qvfr_proxy_mode: 1 (passes through)");

    if (launcher) {
        using InitFn = void*(VR_CALLTYPE*)(int*, int);
        using GetFn = void*(VR_CALLTYPE*)();
        using GenericFn = void*(VR_CALLTYPE*)(const char*, int*);
        using ShutdownFn = void(VR_CALLTYPE*)();
        const auto init = (InitFn)GetProcAddress(m, "VR_Init");
        const auto compositor = (GetFn)GetProcAddress(m, "VRCompositor");
        const auto overlay = (GetFn)GetProcAddress(m, "VROverlay");
        const auto system = (GetFn)GetProcAddress(m, "VRSystem");
        const auto generic = (GenericFn)GetProcAddress(m, "VR_GetGenericInterface");
        const auto shutdown = (ShutdownFn)GetProcAddress(m, "VR_Shutdown");
        if (!init || !compositor || !overlay || !system || !generic || !shutdown) return 1;
        int error = -1;
        void* sys = init(&error, 1 /* VRApplication_Scene */);
        HMODULE backend = GetModuleHandleW(fake.c_str());
        Check(backend != nullptr, "the backend is opencomposite= (the stand-in), though path=openvr");
        if (!backend) return 1;
        const auto fakeGet = [&](const char* export_) { return ((GetFn)GetProcAddress(backend, export_))(); };
        using CountFn = int (*)();
        const auto inits = (CountFn)GetProcAddress(backend, "fake_backend_inits");
        const auto shutdowns = (CountFn)GetProcAddress(backend, "fake_backend_shutdowns");
        Check(error == 0 && sys == fakeGet("VRSystem") && inits && inits() == 1,
              "VR_Init: the backend's own IVRSystem (no wrapper)");
        int genericError = -1;
        Check(system() == fakeGet("VRSystem") && compositor() == fakeGet("VRCompositor") &&
                  overlay() == fakeGet("VROverlay"),
              "VRSystem, VRCompositor, VROverlay: the backend's own");
        Check(generic("IVRCompositor_029", &genericError) == fakeGet("fake_backend_generic") &&
                  generic("IVROverlay_007", &genericError) == fakeGet("fake_backend_generic") && genericError == 0,
              "VR_GetGenericInterface: the backend's own");
        Check(Env(L"XR_API_LAYER_PATH").empty() && Env(L"XR_ENABLE_API_LAYERS").empty(),
              "no OpenXR layer of the proxy's set up for the loader");
        shutdown();
        Check(shutdowns && shutdowns() == 1, "VR_Shutdown reaches the backend");
    } else {
        using PresentFn = bool(VR_CALLTYPE*)();
        const auto present = (PresentFn)GetProcAddress(m, "VR_IsHmdPresent");
        if (!present) return 1;
        present();  // the first export call loads the settings and the backend
    }

    const std::string log = ReadNewestLog(home / L"logs");
    const std::string valve = "qvfr\\openvr\\openvr_api.dll";
    if (launcher) {
        Check(Has(log, "Pass-through: the game was started by Sim-QVFR's launcher") &&
                  Has(log, "Backend: " + Utf8(fake.wstring())),
              "log: the pass-through line and the backend");
        Check(Has(log, "Pass-through: the game gets the backend's own interfaces"), "log: VR_Init passes through");
        Check(!Has(log, "IVRSystem_026") && !Has(log, "wrap=0"), "log: none of VR_Init's own steps");
        Check(!Has(log, "ERROR:") && !Has(log, "Warning box"), "log: no ERROR, no warning box");
    } else if (missing) {
        Check(Has(log, "Pass-through: ERROR: OpenComposite " + Utf8(oc.wstring()) + " is missing"),
              "log: OpenComposite missing named");
        Check(Has(log, "Backend: ") && Has(log, valve) && Has(log, "official Valve 0.9.12"),
              "the backend falls back to the Valve DLL");
    } else {
        Check(!Has(log, "Pass-through"), "log: no pass-through");
        Check(Has(log, "Backend: ") && Has(log, valve) && Has(log, "official Valve 0.9.12"),
              "the backend is path=openvr's Valve DLL");
    }
    printf("case %s: %s (%d failures)\n", name.c_str(), g_failures ? "FAILED" : "OK", g_failures);
    return g_failures ? 1 : 0;
}

}  // namespace

int RunPassthrough(const fs::path& dll, const fs::path& fakeBackend, const fs::path& home, const char* name) {
    if (name && *name) return PassthroughCase(dll, fakeBackend.lexically_normal(), home, name);
    printf("Pass-through (Sim-QVFR's launcher started the game) with a stand-in backend (%ls)\n", fakeBackend.c_str());
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    int failed = 0;
    for (const wchar_t* c : {L"launcher", L"steam", L"missing"}) {
        std::wstring command = L"\"" + std::wstring(self) + L"\" --passthrough " + c;
        STARTUPINFOW si = {sizeof(si)};
        PROCESS_INFORMATION pi = {};
        fflush(stdout);
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
            printf("case %ls: can't start (error %lu)\n", c, GetLastError());
            ++failed;
            continue;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (code) ++failed;
    }
    printf("%s (%d case(s) failed)\n", failed ? "Pass-through test FAILED" : "Pass-through test OK", failed);
    return failed ? 1 : 0;
}
