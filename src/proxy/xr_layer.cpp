// OpenXR API layer in the proxy DLL (see xr_layer.h). The chained calls always go to the next layer or the runtime;
// our own work (extension, action set, gaze, logs) runs inside Guarded, so a fault there only turns the layer into
// a pass-through. Single instance and one session at a time, as OpenComposite creates them (it restarts the session
// on the first Submit and when the game attaches its inputs).

#include "xr_layer.h"

#include <windows.h>

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "common.h"
#include "diag.h"
#include "fps_hud.h"
#include "framegen.h"
#include "gaze_sync.h"
#include "gaze_thread.h"
#include "runtime.h"
#include "time_hist.h"

namespace qvfr::xrlayer {

namespace {

struct Next {
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    PFN_xrDestroyInstance destroyInstance = nullptr;
    PFN_xrGetInstanceProperties getInstanceProperties = nullptr;
    PFN_xrGetSystem getSystem = nullptr;
    PFN_xrGetSystemProperties getSystemProperties = nullptr;
    PFN_xrCreateSession createSession = nullptr;
    PFN_xrDestroySession destroySession = nullptr;
    PFN_xrBeginSession beginSession = nullptr;
    PFN_xrEndSession endSession = nullptr;
    PFN_xrRequestExitSession requestExitSession = nullptr;
    PFN_xrAttachSessionActionSets attach = nullptr;
    PFN_xrSyncActions sync = nullptr;
    PFN_xrSuggestInteractionProfileBindings suggest = nullptr;
    PFN_xrWaitFrame waitFrame = nullptr;
    PFN_xrBeginFrame beginFrame = nullptr;
    PFN_xrEndFrame endFrame = nullptr;
    PFN_xrStringToPath stringToPath = nullptr;
    PFN_xrPathToString pathToString = nullptr;
    PFN_xrCreateActionSet createActionSet = nullptr;
    PFN_xrDestroyActionSet destroyActionSet = nullptr;
    PFN_xrCreateAction createAction = nullptr;
    PFN_xrCreateActionSpace createActionSpace = nullptr;
    PFN_xrCreateReferenceSpace createReferenceSpace = nullptr;
    PFN_xrDestroySpace destroySpace = nullptr;
    PFN_xrLocateSpace locateSpace = nullptr;
    PFN_xrLocateViews locateViews = nullptr;
    PFN_xrGetActionStatePose getActionStatePose = nullptr;
    PFN_xrPollEvent pollEvent = nullptr;
} g_next;

std::mutex g_m;  // everything below
std::atomic<bool> g_loaded{false};
XrInstance g_instance = XR_NULL_HANDLE;
bool g_extEnabled = false;          // XR_EXT_eye_gaze_interaction is on the instance
XrActionSet g_set = XR_NULL_HANDLE;
XrAction g_action = XR_NULL_HANDLE;
bool g_bindingsSuggested = false;
bool g_gazeTried = false;           // CreateGazeAction ran for this instance
// OpenComposite's set for finding controllers. For a game that reads no input of its own (AMS2) it syncs that set alone,
// twice a frame until a controller is on, and only waits for the event of a new interaction profile.
constexpr char kQuerySetName[] = "opencomposite-internal-info-set";
XrActionSet g_querySet = XR_NULL_HANDLE;

struct Session {
    XrSession h = XR_NULL_HANDLE;
    int number = 0;                 // 1 = the first session of the process
    bool attached = false;          // our set is attached to it
    XrSpace gazeSpace = XR_NULL_HANDLE, viewSpace = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;  // made when the gaze cannot be located against VIEW
    bool localTried = false;
    uint64_t gazeViaLocal = 0;      // located gazes that went through LOCAL
    uint64_t waits = 0, endFrames = 0;
    uint64_t appSyncs = 0, ownSyncs = 0, gazeOk = 0, gazeInactive = 0, gazeInvalid = 0, locateFail = 0;
    uint64_t gazeFlipped = 0;       // located gazes whose -Z pointed backwards (mirrored in Z)
    double firstGazeMs = -1, lastSampleMs = -1;  // the first located gaze; the last gaze sample logged
    double lastAppSyncMs = -1;               // with more than OpenComposite's query
    double lastQueryMs = -1;
    std::vector<XrActiveActionSet> appSets;  // the game's (OpenComposite's) last active sets, for our own sync
    GazeSync gazeSync;                       // when the layer syncs
    double lastSyncMs = -1;                  // whoever synced
    XrResult lastSync = XR_SUCCESS;
    uint64_t answered = 0;                   // OpenComposite's queries that got the last sync's result
    // The runtime's time in the calls on the game's render thread. A sync without the focus returns at once and says
    // nothing about the cost, so those are apart.
    TimeHist appSyncMs, ownSyncMs, idleSyncMs, lookupMs;
    TimeHist newerMs{0.1};                   // from OpenComposite's last query to the layer's sync
    // The lookup on the gaze thread (gaze_thread.h).
    LatePlaces late;
    XrTime lateTime = 0;                     // this frame's display time
    bool lateOff = false;                    // given up for this session
    uint64_t threaded = 0, notReady = 0;     // frames that left it to the thread, those without its result in time
    TimeHist threadMs, spareMs;              // the lookup there; from its end to the first eye group
    std::string endFrameSig;                 // layer layout of the last logged xrEndFrame
    int endFrameLogs = 0;
    double statsMs = 0;
} g_s;
int g_sessions = 0;

std::mutex g_gm;  // the gaze result (read by the proxy on the game's render thread)
Gaze g_gaze;
std::atomic<int64_t> g_periodNs{0};  // predictedDisplayPeriod of the last xrWaitFrame
std::atomic<int64_t> g_lastDisplayNs{0};  // the last frame's display time (the game's or a generated one)
std::atomic<uint64_t> g_refreshes{0}, g_repeated{0};
hud::Dispatch g_hudApi;
hud::Overlay g_hud;
bool g_shouldRender = false;
GazeThread g_gazeThread;

constexpr double kOwnSyncAfterMs = 50;  // no xrSyncActions with the game's input for this long: we sync ourselves
// OpenComposite's query gets the last sync's result while that is younger than this: the layer's own syncs come at least
// every GazeSync::kEveryMs, and without the gaze the query itself is let through that often.
constexpr double kQueryAnswerMs = 1.5 * GazeSync::kEveryMs;
// The lookup goes to the gaze thread when it takes this long on average, and comes back for the rest of the session once
// this share of its frames (after so many) had no result at the first eye group.
constexpr double kThreadFromMs = 0.05, kThreadLateShare = 0.05;
constexpr uint64_t kThreadJudgedFrames = 500;
constexpr double kSampleForMs = 60000, kSampleEveryMs = 500;  // gaze samples in the log after the first gaze

const char* R(XrResult r) {
    switch (r) {
        case XR_SUCCESS: return "XR_SUCCESS";
        case XR_SESSION_LOSS_PENDING: return "XR_SESSION_LOSS_PENDING";
        case XR_SESSION_NOT_FOCUSED: return "XR_SESSION_NOT_FOCUSED";
        case XR_ERROR_EXTENSION_NOT_PRESENT: return "XR_ERROR_EXTENSION_NOT_PRESENT";
        case XR_ERROR_ACTIONSETS_ALREADY_ATTACHED: return "XR_ERROR_ACTIONSETS_ALREADY_ATTACHED";
        case XR_ERROR_ACTIONSET_NOT_ATTACHED: return "XR_ERROR_ACTIONSET_NOT_ATTACHED";
        case XR_ERROR_PATH_UNSUPPORTED: return "XR_ERROR_PATH_UNSUPPORTED";
        case XR_ERROR_SESSION_NOT_RUNNING: return "XR_ERROR_SESSION_NOT_RUNNING";
        case XR_ERROR_SESSION_LOST: return "XR_ERROR_SESSION_LOST";
        case XR_ERROR_FUNCTION_UNSUPPORTED: return "XR_ERROR_FUNCTION_UNSUPPORTED";
        case XR_ERROR_VALIDATION_FAILURE: return "XR_ERROR_VALIDATION_FAILURE";
        case XR_ERROR_RUNTIME_FAILURE: return "XR_ERROR_RUNTIME_FAILURE";
        case XR_ERROR_HANDLE_INVALID: return "XR_ERROR_HANDLE_INVALID";
        default: return r >= 0 ? "success code" : "error";
    }
}

template <class T>
void Get(XrInstance inst, const char* name, T& fn) {
    PFN_xrVoidFunction f = nullptr;
    if (!g_next.gipa || XR_FAILED(g_next.gipa(inst, name, &f))) f = nullptr;
    fn = reinterpret_cast<T>(f);
    if (!fn) Log("OpenXR layer: next has no %s", name);
}

std::string PathString(XrPath p) {
    if (!g_next.pathToString || p == XR_NULL_PATH) return "(null)";
    char buf[XR_MAX_PATH_LENGTH] = {};
    uint32_t n = 0;
    if (XR_FAILED(g_next.pathToString(g_instance, p, sizeof(buf), &n, buf))) return "(?)";
    return buf;
}

bool RuntimeHasExtension(PFN_xrGetInstanceProcAddr gipa, const char* ext, std::string& list) {
    PFN_xrVoidFunction f = nullptr;
    if (XR_FAILED(gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &f)) || !f) {
        list = "(xrEnumerateInstanceExtensionProperties unavailable)";
        return false;
    }
    auto enumerate = reinterpret_cast<PFN_xrEnumerateInstanceExtensionProperties>(f);
    uint32_t n = 0;
    if (XR_FAILED(enumerate(nullptr, 0, &n, nullptr))) return false;
    std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
    if (XR_FAILED(enumerate(nullptr, n, &n, props.data()))) return false;
    bool found = false;
    for (auto& p : props) {
        list += list.empty() ? "" : " ";
        list += p.extensionName;
        found |= strcmp(p.extensionName, ext) == 0;
    }
    return found;
}

// Instance-level part of the gaze: our action set, the pose action and its binding. Runs inside OpenComposite's first
// xrAttachSessionActionSets, after all its own suggested bindings: done right after the instance was created, SteamVR
// then refused OpenComposite's next suggestion (hp/mixed_reality_controller, XR_ERROR_PATH_UNSUPPORTED) and
// OpenComposite aborted (smoke test A/B 2026-11-02).
void CreateGazeAction() {
    if (!g_next.createActionSet || !g_next.createAction || !g_next.stringToPath || !g_next.suggest) return;
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(si.actionSetName, "ams2qvfr-gaze");
    strcpy_s(si.localizedActionSetName, "ams2-qvfr eye gaze");
    XrResult r = g_next.createActionSet(g_instance, &si, &g_set);
    if (XR_FAILED(r)) {
        Log("OpenXR layer: xrCreateActionSet = %d (%s); no gaze", (int)r, R(r));
        g_set = XR_NULL_HANDLE;
        return;
    }
    XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
    strcpy_s(ai.actionName, "eye-gaze");
    strcpy_s(ai.localizedActionName, "Eye gaze");
    ai.actionType = XR_ACTION_TYPE_POSE_INPUT;
    r = g_next.createAction(g_set, &ai, &g_action);
    if (XR_FAILED(r)) {
        Log("OpenXR layer: xrCreateAction = %d (%s); no gaze", (int)r, R(r));
        g_action = XR_NULL_HANDLE;
        return;
    }
    XrPath profile = XR_NULL_PATH, pose = XR_NULL_PATH;
    g_next.stringToPath(g_instance, "/interaction_profiles/ext/eye_gaze_interaction", &profile);
    g_next.stringToPath(g_instance, "/user/eyes_ext/input/gaze_ext/pose", &pose);
    XrActionSuggestedBinding b{g_action, pose};
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = profile;
    sb.countSuggestedBindings = 1;
    sb.suggestedBindings = &b;
    r = g_next.suggest(g_instance, &sb);
    g_bindingsSuggested = XR_SUCCEEDED(r);
    Log("OpenXR layer: gaze action set created, binding /user/eyes_ext/input/gaze_ext/pose suggested: %d (%s)", (int)r,
        R(r));
}

void LogSystem(XrSystemId sys) {
    if (!g_next.getSystemProperties) return;
    XrSystemEyeGazeInteractionPropertiesEXT eye{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    XrSystemProperties p{XR_TYPE_SYSTEM_PROPERTIES};
    if (g_extEnabled) p.next = &eye;
    XrResult r = g_next.getSystemProperties(g_instance, sys, &p);
    Log("OpenXR layer: system \"%s\" (vendor 0x%X), max layers %u, max swapchain %u x %u, orientation/position tracking "
        "%d/%d, eye gaze interaction supported %s (%d, %s)",
        p.systemName, p.vendorId, p.graphicsProperties.maxLayerCount, p.graphicsProperties.maxSwapchainImageWidth,
        p.graphicsProperties.maxSwapchainImageHeight, p.trackingProperties.orientationTracking,
        p.trackingProperties.positionTracking, g_extEnabled ? (eye.supportsEyeGazeInteraction ? "yes" : "NO") : "(no extension)",
        (int)r, R(r));
    if (XR_FAILED(r)) return;
    char buf[320];
    snprintf(buf, sizeof(buf), "\"%s\" (OpenXR system, vendor 0x%X), eye tracking for applications: %s", p.systemName,
             p.vendorId, g_extEnabled ? (eye.supportsEyeGazeInteraction ? "yes" : "no") : "no (no extension)");
    diag::Set("Headset", buf);
}

void ResetSession() {
    g_gazeThread.Quiet();
    g_hud.Stop();  // destroy its swapchain before the session/VIEW space disappear
    g_shouldRender = false;
    g_periodNs = 0;
    g_lastDisplayNs = 0;
    if (g_next.destroySpace) {
        if (g_s.gazeSpace) g_next.destroySpace(g_s.gazeSpace);
        if (g_s.viewSpace) g_next.destroySpace(g_s.viewSpace);
        if (g_s.localSpace) g_next.destroySpace(g_s.localSpace);
    }
    g_s = Session{};
    std::lock_guard lock(g_gm);
    g_gaze = Gaze{};
}

void LogSessionStats(const char* why) {
    const Session& s = g_s;
    Log("OpenXR layer: session %d %s: %llu xrWaitFrame, %llu xrEndFrame; xrSyncActions by OpenComposite %llu, by the "
        "layer %llu; gaze located %llu (mirrored in Z %llu, through LOCAL %llu), action inactive %llu, orientation "
        "invalid %llu, xrLocateSpace failed %llu",
        s.number, why, (unsigned long long)s.waits, (unsigned long long)s.endFrames, (unsigned long long)s.appSyncs,
        (unsigned long long)s.ownSyncs, (unsigned long long)s.gazeOk, (unsigned long long)s.gazeFlipped,
        (unsigned long long)s.gazeViaLocal,
        (unsigned long long)s.gazeInactive, (unsigned long long)s.gazeInvalid, (unsigned long long)s.locateFail);
    Log("OpenXR layer: session %d syncs %s (%d eye movements compared, %d with a jump at the sync), OpenComposite's queries "
        "for controllers answered without the runtime %llu, the last one before the layer's sync by ms %s; ms on the render "
        "thread: xrSyncActions by OpenComposite %s; by the layer %s; without the focus %s; gaze lookup %s",
        s.number, !s.attached || s.gazeSync.GetMode() == GazeSync::Mode::OnDemand ? "once a second" : "every frame",
        s.gazeSync.Movements(), s.gazeSync.Jumps(), (unsigned long long)s.answered, s.newerMs.Text().c_str(),
        s.appSyncMs.Text().c_str(), s.ownSyncMs.Text().c_str(), s.idleSyncMs.Text().c_str(), s.lookupMs.Text().c_str());
    if (s.threaded)
        Log("OpenXR layer: session %d: gaze thread%s: %llu frames, not ready at the first eye group in %llu; ms: lookup %s; "
            "ready before the group by %s",
            s.number, s.lateOff ? " (off)" : "", (unsigned long long)s.threaded, (unsigned long long)s.notReady,
            s.threadMs.Text().c_str(), s.spareMs.Text().c_str());
}

XrResult Sync(Session& s, const XrActionsSyncInfo& info, TimeHist& hist) {
    const double t = NowMs();
    const XrResult r = g_next.sync(s.h, &info);
    const double end = NowMs();
    (r == XR_SUCCESS ? hist : s.idleSyncMs).Add(end - t);
    s.lastSync = r;
    s.lastSyncMs = end;
    return r;
}

XrQuaternionf Multiply(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// The gaze relative to VIEW. Some gaze providers answer only against LOCAL (the DragonDreams replacement of VIVE's layer
// says so), so when VIEW gives nothing the gaze and VIEW are both located in LOCAL and the difference is taken.
bool LocateGaze(Session& s, XrTime time, XrSpaceLocation& loc) {
    const XrResult r = g_next.locateSpace(s.gazeSpace, s.viewSpace, time, &loc);
    if (XR_SUCCEEDED(r) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) return true;
    if (!s.localTried) {
        s.localTried = true;
        XrReferenceSpaceCreateInfo ri{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        ri.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        ri.poseInReferenceSpace.orientation.w = 1;
        const XrResult rr = g_next.createReferenceSpace ? g_next.createReferenceSpace(s.h, &ri, &s.localSpace)
                                                        : XR_ERROR_FUNCTION_UNSUPPORTED;
        if (XR_FAILED(rr)) s.localSpace = XR_NULL_HANDLE;
        Log("OpenXR layer: session %d: no gaze against VIEW (%d, %s, flags 0x%llX), trying LOCAL: space = %d (%s)", s.number,
            (int)r, R(r), (unsigned long long)loc.locationFlags, (int)rr, R(rr));
    }
    if (s.localSpace) {
        XrSpaceLocation gaze{XR_TYPE_SPACE_LOCATION}, view{XR_TYPE_SPACE_LOCATION};
        if (XR_SUCCEEDED(g_next.locateSpace(s.gazeSpace, s.localSpace, time, &gaze)) &&
            XR_SUCCEEDED(g_next.locateSpace(s.viewSpace, s.localSpace, time, &view)) &&
            (gaze.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
            (view.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            const XrQuaternionf& v = view.pose.orientation;
            const XrQuaternionf toView{-v.x, -v.y, -v.z, v.w};
            loc.pose.orientation = Multiply(toView, gaze.pose.orientation);
            const XrQuaternionf offset{gaze.pose.position.x - view.pose.position.x,
                                       gaze.pose.position.y - view.pose.position.y,
                                       gaze.pose.position.z - view.pose.position.z, 0};
            const XrQuaternionf p = Multiply(Multiply(toView, offset), v);
            loc.pose.position = {p.x, p.y, p.z};
            loc.locationFlags = gaze.locationFlags & view.locationFlags;
            if (s.gazeViaLocal++ == 0) Log("OpenXR layer: session %d: the gaze is located through LOCAL", s.number);
            return true;
        }
    }
    if (XR_FAILED(r)) ++s.locateFail;
    else ++s.gazeInvalid;
    return false;
}

GazeLook LookUp(Session& s, XrTime time, XrSpaceLocation& loc) {
    GazeLook l;
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = g_action;
    XrActionStatePose st{XR_TYPE_ACTION_STATE_POSE};
    const double t = NowMs();
    l.active = XR_SUCCEEDED(g_next.getActionStatePose(s.h, &gi, &st)) && st.isActive;
    l.ok = l.active && LocateGaze(s, time, loc) && Forward(loc.pose.orientation, l.dir);
    s.lookupMs.Add(NowMs() - t);
    return l;
}

void LogSyncChange(const Session& s, GazeSync::Change change) {
    const GazeSync& g = s.gazeSync;
    switch (change) {
        case GazeSync::Change::None: return;
        case GazeSync::Change::OnDemand:
            Log("OpenXR layer: session %d: the runtime's gaze is fresh without xrSyncActions (%d eye movements, %d with a "
                "jump at the sync): one a second from now on",
                s.number, g.Movements(), g.Jumps());
            return;
        case GazeSync::Change::Latched:
            Log("OpenXR layer: session %d: the runtime's gaze is the one of the last xrSyncActions (%d eye movements, %d "
                "with a jump at the sync, the last by %.1f deg): one in every frame, right after xrWaitFrame",
                s.number, g.Movements(), g.Jumps(), g.LastJumpDeg());
            return;
        case GazeSync::Change::Unclear:
            Log("OpenXR layer: session %d: whether the runtime's gaze needs xrSyncActions is unclear (%d eye movements, %d "
                "with a jump at the sync): one in every frame",
                s.number, g.Movements(), g.Jumps());
            return;
        case GazeSync::Change::Back:
            Log("OpenXR layer: session %d: the gaze jumped at the last syncs (%.1f deg): one in every frame again", s.number,
                g.LastJumpDeg());
            return;
    }
}

// A lookup's result, as ReadGaze gives it.
void Deliver(Session& s, const GazeLook& look, const XrSpaceLocation& loc) {
    const double now = NowMs();
    Gaze g;
    g.seq = s.waits;
    if (!look.active) ++s.gazeInactive;
    if (look.ok) {
        const double(&d)[3] = look.dir;
        // An eye cannot look backwards: -Z of the pose pointing behind the head means a runtime whose gaze pose has +Z
        // forward with right and up as usual (Pimax's SteamVR driver "aapvr"; the fully reversed vector would move the
        // focus left for a gaze to the right and down for a gaze up). The gaze is then the pose's -Z mirrored in Z.
        const bool flipped = d[2] > 0;
        g.dir[0] = (float)d[0];
        g.dir[1] = (float)d[1];
        g.dir[2] = (float)(flipped ? -d[2] : d[2]);
        g.ok = true;
        if (flipped && s.gazeFlipped++ == 0)
            Log("OpenXR layer: session %d: the gaze pose's -Z points backwards (%.4f, %.4f, %.4f); the runtime "
                "has +Z forward, the gaze is mirrored in Z",
                s.number, d[0], d[1], d[2]);
        if (s.gazeOk++ == 0) {
            s.firstGazeMs = now;
            Log("OpenXR layer: session %d: first gaze, direction (%.4f, %.4f, %.4f), flags 0x%llX, position "
                "(%.3f, %.3f, %.3f) m",
                s.number, g.dir[0], g.dir[1], g.dir[2], (unsigned long long)loc.locationFlags,
                loc.pose.position.x, loc.pose.position.y, loc.pose.position.z);
        }
        // A minute of samples, to see how a runtime reports the gaze (head-relative or not).
        if (now - s.firstGazeMs < kSampleForMs && (s.lastSampleMs < 0 || now - s.lastSampleMs >= kSampleEveryMs)) {
            s.lastSampleMs = now;
            constexpr double kRadToDeg = 57.29577951308232;
            Log("OpenXR layer: gaze sample %.1f s: %.1f deg right, %.1f deg up%s, position (%.3f, %.3f, %.3f) m",
                (now - s.firstGazeMs) / 1000, std::atan2(g.dir[0], -g.dir[2]) * kRadToDeg,
                std::atan2(g.dir[1], -g.dir[2]) * kRadToDeg, flipped ? " (mirrored in Z)" : "", loc.pose.position.x,
                loc.pose.position.y, loc.pose.position.z);
        }
    }
    {
        std::lock_guard lock(g_gm);
        g_gaze = g;
    }
}

// The thread's lookup of this frame, or, when it was not ready at the first eye group, of the frame before.
bool DeliverLate(Session& s, uint64_t frame, double* doneMs = nullptr) {
    GazeThread::Result r;
    if (!g_gazeThread.Take(frame, r)) return false;
    s.threadMs.Add(r.ms);
    s.gazeSync.Skipped(r.look.active);
    Deliver(s, r.look, r.loc);
    if (doneMs) *doneMs = r.doneMs;
    return true;
}

// Whether this frame's lookup may go to the gaze thread. A gaze located through LOCAL takes more calls, and a layer of
// another maker below ours may not expect a second thread. Once used, the thread stays: a mean round the limit would switch
// to and fro.
bool WantsThread(const Session& s, bool sync) {
    return !sync && !s.lateOff && s.gazeSync.GetMode() == GazeSync::Mode::OnDemand && !s.gazeViaLocal &&
           (s.threaded || s.lookupMs.Mean() >= kThreadFromMs) && !runtime::MovedLayerHasGaze();
}

// After xrWaitFrame: our own sync, unless OpenComposite syncs the game's input itself, then the gaze at the display time,
// here or on the gaze thread.
void UpdateGaze(XrSession session, XrTime time) {
    Session& s = g_s;
    if (session != s.h || !s.attached || !s.gazeSpace || !s.viewSpace) return;
    const double now = NowMs();
    const bool sync = (s.lastAppSyncMs < 0 || now - s.lastAppSyncMs > kOwnSyncAfterMs) && s.gazeSync.Due(now);
    DeliverLate(s, s.waits - 1);
    if (s.late.Plan(WantsThread(s, sync))) {
        s.lateTime = time;
        if (s.threaded++ == 0)
            Log("OpenXR layer: session %d: the gaze lookup goes to a thread of its own (it took %.3f ms of the game's)",
                s.number, s.lookupMs.Mean());
    } else {
        const bool compare = sync && s.gazeSync.Compares();
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        GazeLook before;
        if (compare) before = LookUp(s, time, loc);
        if (sync) {
            std::vector<XrActiveActionSet> sets = s.appSets;  // keep OpenComposite's sets active as it last asked
            sets.push_back({g_set, XR_NULL_PATH});
            XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
            si.countActiveActionSets = (uint32_t)sets.size();
            si.activeActionSets = sets.data();
            const XrResult r = Sync(s, si, s.ownSyncMs);
            if (s.lastQueryMs >= 0 && now - s.lastQueryMs < kOwnSyncAfterMs) s.newerMs.Add(now - s.lastQueryMs);
            if (s.ownSyncs++ == 0)
                Log("OpenXR layer: session %d: OpenComposite syncs no input of the game, the layer syncs itself (with %zu of "
                    "OpenComposite's sets): %d (%s)",
                    s.number, s.appSets.size(), (int)r, R(r));
        }
        const GazeLook look = LookUp(s, time, loc);
        if (sync) LogSyncChange(s, s.gazeSync.Synced(now, s.lastSync == XR_SUCCESS, compare ? &before : nullptr, look));
        else s.gazeSync.Skipped(look.active);
        Deliver(s, look, loc);
    }
    const int interval = Cfg().statsIntervalS;
    if (s.statsMs == 0) s.statsMs = now;
    if (interval > 0 && now - s.statsMs >= interval * 1000.0) {
        s.statsMs = now;
        LogSessionStats("so far");
    }
}

const char* LayerTypeName(XrStructureType t) {
    switch (t) {
        case XR_TYPE_COMPOSITION_LAYER_PROJECTION: return "projection";
        case XR_TYPE_COMPOSITION_LAYER_QUAD: return "quad";
        case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: return "cylinder";
        case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR: return "equirect2";
        case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR: return "cube";
        default: return "other";
    }
}

// The layer layout of a frame: logged for the first frames of a session and whenever it changes (a limited number).
void LogEndFrame(const XrFrameEndInfo* info) {
    Session& s = g_s;
    std::string sig;
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        if (!info->layers[i]) continue;
        sig += LayerTypeName(info->layers[i]->type);
        sig += info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION
                   ? std::to_string(reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[i])->viewCount)
                   : "";
        sig += ' ';
    }
    const bool first = s.endFrames <= 3;
    if (!first && (sig == s.endFrameSig || s.endFrameLogs >= 20)) return;
    s.endFrameSig = sig;
    ++s.endFrameLogs;
    Log("OpenXR layer: session %d xrEndFrame %llu: blend mode %d, %u layers: %s", s.number,
        (unsigned long long)s.endFrames, (int)info->environmentBlendMode, info->layerCount, sig.c_str());
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* l = info->layers[i];
        if (!l) continue;
        if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto p = reinterpret_cast<const XrCompositionLayerProjection*>(l);
            for (uint32_t v = 0; v < p->viewCount; ++v) {
                const auto& pv = p->views[v];
                Log("  layer %u projection view %u: swapchain %p rect (%d, %d) %d x %d array %u, fov tan l %.4f r %.4f "
                    "u %.4f d %.4f, flags 0x%llX%s",
                    i, v, (void*)pv.subImage.swapchain, pv.subImage.imageRect.offset.x, pv.subImage.imageRect.offset.y,
                    pv.subImage.imageRect.extent.width, pv.subImage.imageRect.extent.height,
                    pv.subImage.imageArrayIndex, std::tan(pv.fov.angleLeft), std::tan(pv.fov.angleRight),
                    std::tan(pv.fov.angleUp), std::tan(pv.fov.angleDown), (unsigned long long)l->layerFlags,
                    pv.next ? " (with next)" : "");
            }
        } else if (l->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            auto q = reinterpret_cast<const XrCompositionLayerQuad*>(l);
            Log("  layer %u quad: swapchain %p rect %d x %d, size %.3f x %.3f m, position (%.3f, %.3f, %.3f), eye %d, "
                "flags 0x%llX",
                i, (void*)q->subImage.swapchain, q->subImage.imageRect.extent.width, q->subImage.imageRect.extent.height,
                q->size.width, q->size.height, q->pose.position.x, q->pose.position.y, q->pose.position.z,
                (int)q->eyeVisibility, (unsigned long long)l->layerFlags);
        } else {
            Log("  layer %u type %d", i, (int)l->type);
        }
    }
}

// ---------------------------------------------------------------- hooks

XrResult XRAPI_CALL HookGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function);

XrResult XRAPI_CALL HookDestroyInstance(XrInstance instance) {
    framegen::SessionGone();
    Guarded("xr DestroyInstance", [&] {
        std::lock_guard lock(g_m);
        g_gazeThread.Stop();
        Log("OpenXR layer: xrDestroyInstance");
        if (g_s.h) LogSessionStats("at instance end");
        g_hud.Stop();
        g_s = Session{};
        g_set = XR_NULL_HANDLE;
        g_action = XR_NULL_HANDLE;
        g_querySet = XR_NULL_HANDLE;
        g_instance = XR_NULL_HANDLE;
        std::lock_guard g(g_gm);
        g_gaze = Gaze{};
    });
    const XrResult r = g_next.destroyInstance(instance);
    framegen::SessionReleased();
    return r;
}

XrResult XRAPI_CALL HookGetSystem(XrInstance instance, const XrSystemGetInfo* info, XrSystemId* systemId) {
    XrResult r = g_next.getSystem(instance, info, systemId);
    Guarded("xr GetSystem", [&] {
        std::lock_guard lock(g_m);
        static int logs = 0;
        if (logs++ >= 4) return;
        Log("OpenXR layer: xrGetSystem(form factor %d) = %d (%s)", info ? (int)info->formFactor : -1, (int)r, R(r));
        if (XR_SUCCEEDED(r) && logs == 1) LogSystem(*systemId);
    });
    return r;
}

XrResult XRAPI_CALL CreateHudSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain);

XrResult XRAPI_CALL HookCreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
    ID3D11Device* device = nullptr;  // the one the session runs on: the game's, or frame generation's own
    XrResult r = framegen::CreateSession(instance, info, session, &device);
    Guarded("xr CreateSession", [&] {
        std::lock_guard lock(g_m);
        const XrBaseInStructure* gb = info ? static_cast<const XrBaseInStructure*>(info->next) : nullptr;
        Log("OpenXR layer: xrCreateSession = %d (%s), graphics binding type %d%s", (int)r, R(r), gb ? (int)gb->type : 0,
            gb && gb->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR ? " (D3D11)" : "");
        if (XR_FAILED(r)) return;
        if (g_s.h) {
            Log("OpenXR layer: session %d still open when a new one starts; its gaze state is dropped", g_s.number);
            ResetSession();
        }
        g_s.h = *session;
        g_s.number = ++g_sessions;
        if (g_next.createReferenceSpace) {
            XrReferenceSpaceCreateInfo ri{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
            ri.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
            ri.poseInReferenceSpace.orientation.w = 1;
            XrResult rr = g_next.createReferenceSpace(*session, &ri, &g_s.viewSpace);
            if (XR_FAILED(rr)) {
                g_s.viewSpace = XR_NULL_HANDLE;
                Log("OpenXR layer: VIEW reference space = %d (%s)", (int)rr, R(rr));
            }
        }
        XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
        if (info && g_next.getSystemProperties)
            g_next.getSystemProperties(instance, info->systemId, &props);
        hud::Dispatch hudApi = g_hudApi;
        if (hudApi.create) hudApi.create = CreateHudSwapchain;
        g_hud.Start(*session, g_s.viewSpace, device, props.graphicsProperties.maxLayerCount, hudApi);
    });
    return r;
}

XrResult XRAPI_CALL HookDestroySession(XrSession session) {
    framegen::SessionGone();
    Guarded("xr DestroySession", [&] {
        std::lock_guard lock(g_m);
        if (session != g_s.h) return;
        LogSessionStats("ends (xrDestroySession)");
        ResetSession();
    });
    const XrResult r = g_next.destroySession(session);
    framegen::SessionReleased();
    return r;
}

XrResult XRAPI_CALL HookBeginSession(XrSession session, const XrSessionBeginInfo* info) {
    XrResult r = g_next.beginSession(session, info);
    if (XR_SUCCEEDED(r)) framegen::SessionBegun(session);
    Guarded("xr BeginSession", [&] {
        std::lock_guard lock(g_m);
        Log("OpenXR layer: session %d xrBeginSession(view configuration %d) = %d (%s)", session == g_s.h ? g_s.number : -1,
            info ? (int)info->primaryViewConfigurationType : -1, (int)r, R(r));
    });
    return r;
}

XrResult XRAPI_CALL HookEndSession(XrSession session) {
    framegen::SessionEnding(session);
    XrResult r = g_next.endSession(session);
    Guarded("xr EndSession", [&] {
        std::lock_guard lock(g_m);
        Log("OpenXR layer: session %d xrEndSession = %d (%s)", session == g_s.h ? g_s.number : -1, (int)r, R(r));
    });
    return r;
}

XrResult XRAPI_CALL HookRequestExitSession(XrSession session) {
    XrResult r = g_next.requestExitSession(session);
    Guarded("xr RequestExitSession", [&] {
        std::lock_guard lock(g_m);
        Log("OpenXR layer: session %d xrRequestExitSession = %d (%s)", session == g_s.h ? g_s.number : -1, (int)r, R(r));
    });
    return r;
}

XrResult XRAPI_CALL HookSuggest(XrInstance instance, const XrInteractionProfileSuggestedBinding* info) {
    XrResult r = g_next.suggest(instance, info);
    Guarded("xr Suggest", [&] {
        std::lock_guard lock(g_m);
        static int logs = 0;
        if (!info || logs++ >= 40) return;
        std::string paths;
        for (uint32_t i = 0; i < info->countSuggestedBindings && i < 8; ++i)
            paths += " " + PathString(info->suggestedBindings[i].binding);
        Log("OpenXR layer: OpenComposite xrSuggestInteractionProfileBindings(%s, %u bindings:%s) = %d (%s)",
            PathString(info->interactionProfile).c_str(), info->countSuggestedBindings, paths.c_str(), (int)r, R(r));
    });
    return r;
}

XrResult XRAPI_CALL HookAttach(XrSession session, const XrSessionActionSetsAttachInfo* info) {
    bool done = false;
    XrResult r = XR_SUCCESS;
    Guarded("xr Attach", [&] {
        std::lock_guard lock(g_m);
        if (info && session == g_s.h && g_extEnabled && Cfg().gazeRead && !g_set && !g_gazeTried) {
            g_gazeTried = true;  // once per instance: after the first attach no binding can be suggested any more
            CreateGazeAction();
        }
        const bool ours = info && session == g_s.h && g_set && g_bindingsSuggested && !g_s.attached;
        Log("OpenXR layer: session %d OpenComposite xrAttachSessionActionSets(%u sets)%s", g_s.number,
            info ? info->countActionSets : 0, ours ? ", the gaze set added" : "");
        if (!ours) return;
        std::vector<XrActionSet> sets(info->actionSets, info->actionSets + info->countActionSets);
        sets.push_back(g_set);
        XrSessionActionSetsAttachInfo ai = *info;
        ai.countActionSets = (uint32_t)sets.size();
        ai.actionSets = sets.data();
        r = g_next.attach(session, &ai);
        if (XR_FAILED(r)) {
            Log("OpenXR layer: attach with the gaze set = %d (%s); retried without it, no gaze in this session", (int)r,
                R(r));
            return;  // done stays false: OpenComposite's own call below
        }
        done = true;
        g_s.attached = true;
        XrActionSpaceCreateInfo si{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        si.action = g_action;
        si.poseInActionSpace.orientation.w = 1;
        XrResult rs = g_next.createActionSpace(session, &si, &g_s.gazeSpace);
        if (XR_FAILED(rs)) g_s.gazeSpace = XR_NULL_HANDLE;
        Log("OpenXR layer: session %d: gaze set attached, action space = %d (%s), VIEW space %s", g_s.number, (int)rs,
            R(rs), g_s.viewSpace ? "ok" : "MISSING");
        diag::Set("OpenXR mod layer", XR_SUCCEEDED(rs) && g_s.viewSpace ? "loaded, gaze action set attached to the session"
                                                                         : "loaded, gaze action set attached, NO gaze space");
    });
    if (done) return r;
    r = g_next.attach(session, info);
    if (XR_FAILED(r)) Guarded("xr Attach (log)", [&] { Log("OpenXR layer: xrAttachSessionActionSets = %d (%s)", (int)r, R(r)); });
    return r;
}

// Whether the sets are the ones of OpenComposite's query for controllers and nothing else.
bool OnlyQuery(const XrActionsSyncInfo& info) {
    if (!g_querySet || !info.countActiveActionSets) return false;
    for (uint32_t i = 0; i < info.countActiveActionSets; ++i)
        if (info.activeActionSets[i].actionSet != g_querySet) return false;
    return true;
}

// OpenComposite's xrSyncActions. Its query for controllers is not worth the runtime's time twice a frame: it gets the last
// sync's result, and the layer's own syncs carry its sets. Without the gaze in the session it goes through once in a while.
XrResult XRAPI_CALL HookSync(XrSession session, const XrActionsSyncInfo* info) {
    bool done = false;
    XrResult r = XR_SUCCESS;
    Guarded("xr Sync", [&] {
        std::lock_guard lock(g_m);
        Session& s = g_s;
        if (!info || session != s.h) return;
        const bool query = OnlyQuery(*info);
        if (!s.attached && !query) return;
        const double now = NowMs();
        const XrActiveActionSet* const first = info->activeActionSets;
        const bool same = std::equal(s.appSets.begin(), s.appSets.end(), first, first + info->countActiveActionSets,
                                     [](const XrActiveActionSet& a, const XrActiveActionSet& b) {
                                         return a.actionSet == b.actionSet && a.subactionPath == b.subactionPath;
                                     });
        if (!same) {
            s.appSets.assign(first, first + info->countActiveActionSets);
            s.gazeSync.Changed();
        }
        if (query) {
            s.lastQueryMs = now;
            const double answerMs = s.attached ? kQueryAnswerMs : GazeSync::kEveryMs;
            if (same && s.lastSyncMs >= 0 && now - s.lastSyncMs < answerMs && (s.attached || !s.gazeSync.Pending()) &&
                (s.lastSync == XR_SUCCESS || s.lastSync == XR_SESSION_NOT_FOCUSED)) {
                r = s.lastSync;
                done = true;
                if (s.answered++ == 0)
                    Log("OpenXR layer: session %d: OpenComposite syncs only to find controllers; from now on it gets the "
                        "last sync's result",
                        s.number);
                return;
            }
        } else {
            s.lastAppSyncMs = now;
        }
        std::vector<XrActiveActionSet> sets = s.appSets;
        if (s.attached) sets.push_back({g_set, XR_NULL_PATH});
        XrActionsSyncInfo si = *info;
        si.countActiveActionSets = (uint32_t)sets.size();
        si.activeActionSets = sets.data();
        r = Sync(s, si, s.appSyncMs);
        s.gazeSync.SyncedElsewhere(now);
        done = true;
        if (s.appSyncs++ == 0)
            Log("OpenXR layer: session %d: first xrSyncActions from OpenComposite (%u sets)%s: %d (%s)", s.number,
                info->countActiveActionSets, s.attached ? ", the gaze set added" : "", (int)r, R(r));
    });
    return done ? r : g_next.sync(session, info);
}

XrResult XRAPI_CALL HookCreateActionSet(XrInstance instance, const XrActionSetCreateInfo* info, XrActionSet* set) {
    const XrResult r = g_next.createActionSet(instance, info, set);
    if (XR_SUCCEEDED(r) && info && set && strncmp(info->actionSetName, kQuerySetName, sizeof(info->actionSetName)) == 0)
        Guarded("xr CreateActionSet", [&] {
            std::lock_guard lock(g_m);
            g_querySet = *set;
        });
    return r;
}

// A set that goes is not synced any more.
XrResult XRAPI_CALL HookDestroyActionSet(XrActionSet set) {
    Guarded("xr DestroyActionSet", [&] {
        std::lock_guard lock(g_m);
        std::erase_if(g_s.appSets, [&](const XrActiveActionSet& a) { return a.actionSet == set; });
        if (g_querySet == set) g_querySet = XR_NULL_HANDLE;
    });
    return g_next.destroyActionSet(set);
}

// A frame for the refresh at `t`: the refreshes since the last one, and those the runtime showed an older frame in.
void NoteDisplayTime(int64_t t, int64_t period, bool fresh) {
    const int64_t prev = g_lastDisplayNs.exchange(t);
    if (prev <= 0 || t <= prev || period <= 0) return;
    const int64_t spanned = (t - prev + period / 2) / period;
    if (spanned < 1 || spanned >= 1000) return;
    g_refreshes += (uint64_t)spanned;
    g_repeated += (uint64_t)(spanned - (fresh ? 1 : 0));
}

// The performance overlay over `info`, in storage of the caller's thread. Under g_m.
struct WithHud {
    XrFrameEndInfo info{};
    XrCompositionLayerQuad quad{};
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    bool added = false;

    void Prepare(const XrFrameEndInfo* from, bool shouldRender) {
        added = false;
        // A HUD problem must not trip the proxy's global diagnostic kill switch or interrupt the scene.
        try {
            added = g_hud.Prepare(from, info, quad, layers, shouldRender);
        } catch (...) { g_hud.Disable("exception while preparing overlay"); }
    }
    void Ended(XrResult r) {
        try { g_hud.Ended(r, added); }
        catch (...) { g_hud.Disable("exception while sampling frames"); }
    }
};

// Frame generation's presenter sends the frames of its sessions: the overlay goes in there, every refresh.
framegen::Presenting ForPresenter() {
    static WithHud hud;  // the presenter's thread
    framegen::Presenting p;
    p.prepare = [](const XrFrameEndInfo* info, bool shouldRender) {
        std::lock_guard lock(g_m);
        hud.Prepare(info, shouldRender);
        return hud.added ? &hud.info : info;
    };
    p.ended = [](XrResult r) {
        std::lock_guard lock(g_m);
        hud.Ended(r);
    };
    p.shown = NoteDisplayTime;
    return p;
}

XrResult XRAPI_CALL HookWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    XrResult r = framegen::Wait(session, info, state);
    if (XR_SUCCEEDED(r) && state) {
        g_periodNs = state->predictedDisplayPeriod;
        if (!framegen::Owns(session)) NoteDisplayTime(state->predictedDisplayTime, state->predictedDisplayPeriod, true);
    }
    if (XR_SUCCEEDED(r) && state)
        Guarded("xr WaitFrame", [&] {
            std::lock_guard lock(g_m);
            if (session != g_s.h) return;
            g_shouldRender = state->shouldRender == XR_TRUE;
            if (g_s.waits++ == 0)
                Log("OpenXR layer: session %d: first xrWaitFrame, period %.3f ms, shouldRender %d", g_s.number,
                    state->predictedDisplayPeriod / 1e6, state->shouldRender);
            UpdateGaze(session, state->predictedDisplayTime);
        });
    return r;
}

XrResult XRAPI_CALL HookBeginFrame(XrSession session, const XrFrameBeginInfo* info) {
    if (framegen::Owns(session)) return XR_SUCCESS;  // the presenter begins the runtime's frames
    return g_next.beginFrame(session, info);
}

// The swapchains of a session on frame generation's device: stand-ins on the game's.
XrResult XRAPI_CALL HookCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain) {
    XrResult r = XR_SUCCESS;
    const double from = NowMs();
    if (!framegen::CreateSwapchain(session, info, chain, r)) r = g_hudApi.create(session, info, chain);
    static std::atomic<int> logs{0};
    if (XR_FAILED(r) && info && logs++ < 10)
        Log("OpenXR layer: ERROR: xrCreateSwapchain(%u x %u, format %lld) = %d (%s) after %.0f ms%s", info->width,
            info->height, (long long)info->format, (int)r, R(r), NowMs() - from,
            framegen::Owns(session) ? ", frame generation's session" : "");
    return r;
}

// The performance overlay's own swapchain.
XrResult XRAPI_CALL CreateHudSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain) {
    framegen::Quiet(session);
    return g_hudApi.create(session, info, chain);
}

XrResult XRAPI_CALL HookDestroySwapchain(XrSwapchain chain) {
    XrResult r = XR_SUCCESS;
    return framegen::DestroySwapchain(chain, r) ? r : g_hudApi.destroy(chain);
}

XrResult XRAPI_CALL HookEnumerateSwapchainImages(XrSwapchain chain, uint32_t capacity, uint32_t* count,
                                                 XrSwapchainImageBaseHeader* images) {
    XrResult r = XR_SUCCESS;
    return framegen::EnumerateImages(chain, capacity, count, images, r) ? r
                                                                        : g_hudApi.images(chain, capacity, count, images);
}

XrResult XRAPI_CALL HookAcquireSwapchainImage(XrSwapchain chain, const XrSwapchainImageAcquireInfo* info, uint32_t* index) {
    XrResult r = XR_SUCCESS;
    return framegen::Acquire(chain, index, r) ? r : g_hudApi.acquire(chain, info, index);
}

XrResult XRAPI_CALL HookWaitSwapchainImage(XrSwapchain chain, const XrSwapchainImageWaitInfo* info) {
    XrResult r = XR_SUCCESS;
    return framegen::WaitImage(chain, r) ? r : g_hudApi.wait(chain, info);
}

XrResult XRAPI_CALL HookReleaseSwapchainImage(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info) {
    XrResult r = XR_SUCCESS;
    return framegen::Release(chain, r) ? r : g_hudApi.release(chain, info);
}

XrResult XRAPI_CALL HookDestroySpace(XrSpace space) {
    return framegen::DestroySpace(space) ? XR_SUCCESS : g_next.destroySpace(space);
}

XrResult XRAPI_CALL HookEndFrame(XrSession session, const XrFrameEndInfo* info) {
    const bool own = framegen::Owns(session);
    WithHud hud;
    bool shouldRender = false;
    Guarded("xr EndFrame", [&] {
        std::lock_guard lock(g_m);
        if (session != g_s.h || !info) return;
        shouldRender = g_shouldRender;
        ++g_s.endFrames;
        LogEndFrame(info);
        if (!own) hud.Prepare(info, shouldRender);
    });
    if (own) return framegen::End(session, info, shouldRender);
    const XrResult r = g_next.endFrame(session, hud.added ? &hud.info : info);  // exactly one downstream EndFrame
    std::lock_guard lock(g_m);
    if (session == g_s.h) hud.Ended(r);
    return r;
}

// Session states and interaction profile changes: OpenComposite attaches its action sets only once the session is
// FOCUSED (and AMS2 never loads inputs), so the states explain a missing gaze.
XrResult XRAPI_CALL HookPollEvent(XrInstance instance, XrEventDataBuffer* ev) {
    XrResult r = g_next.pollEvent(instance, ev);
    if (r == XR_SUCCESS && ev)
        Guarded("xr PollEvent", [&] {
            std::lock_guard lock(g_m);
            if (ev->type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED &&
                reinterpret_cast<const XrEventDataSessionStateChanged*>(ev)->session == g_s.h)
                g_s.gazeSync.Changed();
            static int logs = 0;
            if (logs >= 60) return;
            if (ev->type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                ++logs;
                auto* e = reinterpret_cast<const XrEventDataSessionStateChanged*>(ev);
                static const char* const names[] = {"UNKNOWN", "IDLE", "READY", "SYNCHRONIZED", "VISIBLE",
                                                    "FOCUSED", "STOPPING", "LOSS_PENDING", "EXITING"};
                const int st = (int)e->state;
                Log("OpenXR layer: session %d state %s%s", e->session == g_s.h ? g_s.number : -1,
                    st >= 0 && st <= 8 ? names[st] : "?",
                    st == XR_SESSION_STATE_FOCUSED && !g_s.attached ? " (OpenComposite may attach its action sets now)"
                                                                    : "");
            } else if (ev->type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
                ++logs;
                Log("OpenXR layer: interaction profile changed (session %d)", g_s.number);
            }
        });
    return r;
}

struct HookEntry {
    const char* name;
    PFN_xrVoidFunction fn;
    void* next;  // the next function must exist for the hook to be returned
};

HookEntry* Hooks(size_t& n) {
    static HookEntry hooks[] = {
        {"xrGetInstanceProcAddr", (PFN_xrVoidFunction)HookGetInstanceProcAddr, &g_next.gipa},
        {"xrDestroyInstance", (PFN_xrVoidFunction)HookDestroyInstance, &g_next.destroyInstance},
        {"xrGetSystem", (PFN_xrVoidFunction)HookGetSystem, &g_next.getSystem},
        {"xrCreateSession", (PFN_xrVoidFunction)HookCreateSession, &g_next.createSession},
        {"xrDestroySession", (PFN_xrVoidFunction)HookDestroySession, &g_next.destroySession},
        {"xrBeginSession", (PFN_xrVoidFunction)HookBeginSession, &g_next.beginSession},
        {"xrEndSession", (PFN_xrVoidFunction)HookEndSession, &g_next.endSession},
        {"xrRequestExitSession", (PFN_xrVoidFunction)HookRequestExitSession, &g_next.requestExitSession},
        {"xrSuggestInteractionProfileBindings", (PFN_xrVoidFunction)HookSuggest, &g_next.suggest},
        {"xrAttachSessionActionSets", (PFN_xrVoidFunction)HookAttach, &g_next.attach},
        {"xrSyncActions", (PFN_xrVoidFunction)HookSync, &g_next.sync},
        {"xrCreateActionSet", (PFN_xrVoidFunction)HookCreateActionSet, &g_next.createActionSet},
        {"xrDestroyActionSet", (PFN_xrVoidFunction)HookDestroyActionSet, &g_next.destroyActionSet},
        {"xrWaitFrame", (PFN_xrVoidFunction)HookWaitFrame, &g_next.waitFrame},
        {"xrBeginFrame", (PFN_xrVoidFunction)HookBeginFrame, &g_next.beginFrame},
        {"xrEndFrame", (PFN_xrVoidFunction)HookEndFrame, &g_next.endFrame},
        {"xrCreateSwapchain", (PFN_xrVoidFunction)HookCreateSwapchain, &g_hudApi.create},
        {"xrDestroySwapchain", (PFN_xrVoidFunction)HookDestroySwapchain, &g_hudApi.destroy},
        {"xrEnumerateSwapchainImages", (PFN_xrVoidFunction)HookEnumerateSwapchainImages, &g_hudApi.images},
        {"xrAcquireSwapchainImage", (PFN_xrVoidFunction)HookAcquireSwapchainImage, &g_hudApi.acquire},
        {"xrWaitSwapchainImage", (PFN_xrVoidFunction)HookWaitSwapchainImage, &g_hudApi.wait},
        {"xrReleaseSwapchainImage", (PFN_xrVoidFunction)HookReleaseSwapchainImage, &g_hudApi.release},
        {"xrDestroySpace", (PFN_xrVoidFunction)HookDestroySpace, &g_next.destroySpace},
        {"xrPollEvent", (PFN_xrVoidFunction)HookPollEvent, &g_next.pollEvent},
    };
    n = sizeof(hooks) / sizeof(hooks[0]);
    return hooks;
}

XrResult XRAPI_CALL HookGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    if (!g_next.gipa) return XR_ERROR_FUNCTION_UNSUPPORTED;  // no instance was created through the layer yet
    XrResult r = g_next.gipa(instance, name, function);
    if (XR_FAILED(r) || !name || !function || !*function || g_diagDisabled.load()) return r;
    size_t n = 0;
    HookEntry* hooks = Hooks(n);
    for (size_t i = 0; i < n; ++i)
        if (strcmp(name, hooks[i].name) == 0 && *static_cast<void**>(hooks[i].next)) {
            *function = hooks[i].fn;
            break;
        }
    return r;
}

void ResolveNext(XrInstance inst) {
    Get(inst, "xrEnumerateSwapchainFormats", g_hudApi.formats);
    Get(inst, "xrCreateSwapchain", g_hudApi.create);
    Get(inst, "xrDestroySwapchain", g_hudApi.destroy);
    Get(inst, "xrEnumerateSwapchainImages", g_hudApi.images);
    Get(inst, "xrAcquireSwapchainImage", g_hudApi.acquire);
    Get(inst, "xrWaitSwapchainImage", g_hudApi.wait);
    Get(inst, "xrReleaseSwapchainImage", g_hudApi.release);
    Get(inst, "xrDestroyInstance", g_next.destroyInstance);
    Get(inst, "xrGetInstanceProperties", g_next.getInstanceProperties);
    Get(inst, "xrGetSystem", g_next.getSystem);
    Get(inst, "xrGetSystemProperties", g_next.getSystemProperties);
    Get(inst, "xrCreateSession", g_next.createSession);
    Get(inst, "xrDestroySession", g_next.destroySession);
    Get(inst, "xrBeginSession", g_next.beginSession);
    Get(inst, "xrEndSession", g_next.endSession);
    Get(inst, "xrRequestExitSession", g_next.requestExitSession);
    Get(inst, "xrAttachSessionActionSets", g_next.attach);
    Get(inst, "xrSyncActions", g_next.sync);
    Get(inst, "xrSuggestInteractionProfileBindings", g_next.suggest);
    Get(inst, "xrWaitFrame", g_next.waitFrame);
    Get(inst, "xrBeginFrame", g_next.beginFrame);
    Get(inst, "xrEndFrame", g_next.endFrame);
    Get(inst, "xrStringToPath", g_next.stringToPath);
    Get(inst, "xrPathToString", g_next.pathToString);
    Get(inst, "xrCreateActionSet", g_next.createActionSet);
    Get(inst, "xrDestroyActionSet", g_next.destroyActionSet);
    Get(inst, "xrCreateAction", g_next.createAction);
    Get(inst, "xrCreateActionSpace", g_next.createActionSpace);
    Get(inst, "xrCreateReferenceSpace", g_next.createReferenceSpace);
    Get(inst, "xrDestroySpace", g_next.destroySpace);
    Get(inst, "xrLocateSpace", g_next.locateSpace);
    Get(inst, "xrLocateViews", g_next.locateViews);
    Get(inst, "xrGetActionStatePose", g_next.getActionStatePose);
    Get(inst, "xrPollEvent", g_next.pollEvent);
    framegen::SetApi({g_next.waitFrame, g_next.beginFrame, g_next.endFrame, g_hudApi.images, g_hudApi.acquire,
                      g_hudApi.wait, g_hudApi.release, g_next.createSession, g_hudApi.create, g_hudApi.destroy,
                      g_next.destroySpace, g_next.locateViews});
    framegen::SetPresenting(ForPresenter());
}

XrResult XRAPI_CALL CreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo,
                                           XrInstance* instance) {
    if (!info || !layerInfo || !layerInfo->nextInfo || !layerInfo->nextInfo->nextCreateApiLayerInstance ||
        !layerInfo->nextInfo->nextGetInstanceProcAddr)
        return XR_ERROR_INITIALIZATION_FAILED;
    std::lock_guard lock(g_m);
    g_next = Next{};
    g_next.gipa = layerInfo->nextInfo->nextGetInstanceProcAddr;
    XrApiLayerCreateInfo chain = *layerInfo;
    chain.nextInfo = layerInfo->nextInfo->next;

    // OpenComposite's extensions plus XR_EXT_eye_gaze_interaction when the runtime has it.
    std::vector<const char*> exts;
    bool added = false, requested = false;
    Guarded("xr CreateInstance (extensions)", [&] {
        std::string runtimeExts, appExts;
        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
            exts.push_back(info->enabledExtensionNames[i]);
            appExts += appExts.empty() ? "" : " ";
            appExts += info->enabledExtensionNames[i];
            requested |= strcmp(info->enabledExtensionNames[i], XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0;
        }
        // The last link of the chain is the loader's own entry to the runtime. A layer below ours (moved there by
        // runtime.cpp) need not answer xrEnumerateInstanceExtensionProperties before it has an instance.
        const XrApiLayerNextInfo* last = layerInfo->nextInfo;
        std::string below;
        while (last->next) {
            last = last->next;
            below += (below.empty() ? "" : ", ") + std::string(last->layerName);
        }
        const bool has = RuntimeHasExtension(last->nextGetInstanceProcAddr, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME,
                                             runtimeExts) ||
                         runtime::MovedLayerHasGaze();
        Log("OpenXR layer: layers below the mod's: %s", below.empty() ? "none" : below.c_str());
        Log("OpenXR layer: xrCreateInstance by \"%s\" (engine \"%s\", API %u.%u.%u), next layer \"%s\"",
            info->applicationInfo.applicationName, info->applicationInfo.engineName,
            XR_VERSION_MAJOR(info->applicationInfo.apiVersion), XR_VERSION_MINOR(info->applicationInfo.apiVersion),
            XR_VERSION_PATCH(info->applicationInfo.apiVersion), layerInfo->nextInfo->layerName);
        Log("OpenXR layer: extensions requested by OpenComposite: %s", appExts.c_str());
        Log("OpenXR layer: extensions of the runtime: %s", runtimeExts.c_str());
        if (has && !requested) {
            exts.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            added = true;
        }
        if (!has) {
            Log("OpenXR layer: the runtime has no %s; no gaze", XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            diag::Report(diag::Level::Info, "xr-no-gaze-ext",
                         "The OpenXR runtime has no eye tracking for applications (XR_EXT_eye_gaze_interaction), so the "
                         "focus area stays straight ahead (FFR).");
        }
    });
    XrInstanceCreateInfo ci = *info;
    if (added) {
        ci.enabledExtensionCount = (uint32_t)exts.size();
        ci.enabledExtensionNames = exts.data();
    }
    XrResult r = layerInfo->nextInfo->nextCreateApiLayerInstance(&ci, &chain, instance);
    if (XR_FAILED(r) && added) {
        Guarded("xr CreateInstance (log)", [&] {
            Log("OpenXR layer: xrCreateInstance with the gaze extension = %d (%s); retrying without it", (int)r, R(r));
        });
        added = false;
        r = layerInfo->nextInfo->nextCreateApiLayerInstance(info, &chain, instance);
    }
    if (XR_FAILED(r)) {
        Guarded("xr CreateInstance (log)", [&] { Log("OpenXR layer: xrCreateInstance = %d (%s)", (int)r, R(r)); });
        return r;
    }
    g_instance = *instance;
    g_extEnabled = added || requested;
    g_bindingsSuggested = false;
    g_gazeTried = false;
    g_set = XR_NULL_HANDLE;
    g_action = XR_NULL_HANDLE;
    g_querySet = XR_NULL_HANDLE;
    ResolveNext(g_instance);
    Guarded("xr CreateInstance (after)", [&] {
        if (g_next.getInstanceProperties) {
            XrInstanceProperties p{XR_TYPE_INSTANCE_PROPERTIES};
            g_next.getInstanceProperties(g_instance, &p);
            Log("OpenXR layer: instance created, runtime \"%s\" %u.%u.%u, gaze extension %s", p.runtimeName,
                XR_VERSION_MAJOR(p.runtimeVersion), XR_VERSION_MINOR(p.runtimeVersion), XR_VERSION_PATCH(p.runtimeVersion),
                g_extEnabled ? "enabled" : "off");
            char buf[192];
            snprintf(buf, sizeof(buf), "\"%s\" %u.%u.%u", p.runtimeName, XR_VERSION_MAJOR(p.runtimeVersion),
                     XR_VERSION_MINOR(p.runtimeVersion), XR_VERSION_PATCH(p.runtimeVersion));
            diag::Set("OpenXR runtime", buf);
        }
    });
    return r;
}

}  // namespace

bool Loaded() { return g_loaded.load(); }

bool GazeAttached() {
    std::lock_guard lock(g_m);
    return g_s.attached && g_s.gazeSpace && g_s.viewSpace;
}

double DisplayPeriodMs() { return g_periodNs.load() / 1e6; }

void RepeatedFrames(uint64_t& refreshes, uint64_t& repeated) {
    refreshes = g_refreshes.load();
    repeated = g_repeated.load();
}

bool ReadGaze(Gaze& out) {
    if (!g_loaded.load()) return false;
    std::lock_guard lock(g_gm);
    out = g_gaze;
    return out.seq != 0;
}

void EyesAsked() {
    if (!g_loaded.load()) return;
    Guarded("xr gaze thread (start)", [&] {
        std::lock_guard lock(g_m);
        Session& s = g_s;
        if (!s.late.Eyes()) return;
        if (!g_gazeThread.Start({s.waits, s.h, g_action, s.gazeSpace, s.viewSpace, s.lateTime, g_next.getActionStatePose,
                                 g_next.locateSpace})) {
            s.lateOff = true;
            Log("OpenXR layer: no thread for the gaze lookup; it stays on the game's");
        }
    });
}

bool EyeGroupsBegin() {
    if (!g_loaded.load()) return false;
    bool fresh = false;
    Guarded("xr gaze thread (result)", [&] {
        std::lock_guard lock(g_m);
        Session& s = g_s;
        if (!s.late.Groups()) return;
        double doneMs = 0;
        fresh = DeliverLate(s, s.waits, &doneMs);
        if (fresh) {
            s.spareMs.Add(NowMs() - doneMs);
            return;
        }
        ++s.notReady;
        if (s.threaded < kThreadJudgedFrames || (double)s.notReady < kThreadLateShare * (double)s.threaded) return;
        s.lateOff = true;
        Log("OpenXR layer: session %d: the gaze thread was late in %llu of %llu frames; the lookup is the game's thread's "
            "again",
            s.number, (unsigned long long)s.notReady, (unsigned long long)s.threaded);
    });
    return fresh;
}

}  // namespace qvfr::xrlayer

// The loader's entry point (the manifest names no other function).
extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loaderInfo, const char* layerName, XrNegotiateApiLayerRequest* request) {
    using namespace qvfr;
    if (!loaderInfo || !request || loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION ||
        (layerName && strcmp(layerName, xrlayer::kLayerName) != 0))
        return XR_ERROR_INITIALIZATION_FAILED;
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = XR_CURRENT_API_VERSION;
    request->getInstanceProcAddr = xrlayer::HookGetInstanceProcAddr;
    request->createApiLayerInstance = xrlayer::CreateApiLayerInstance;
    xrlayer::g_loaded = true;
    Guarded("xr Negotiate (log)", [&] {
        diag::Set("OpenXR mod layer", "loaded by the OpenXR loader, gaze action set not attached yet");
        Log("OpenXR layer: negotiated with the loader (interface %u..%u, API %u.%u..%u.%u)", loaderInfo->minInterfaceVersion,
            loaderInfo->maxInterfaceVersion, XR_VERSION_MAJOR(loaderInfo->minApiVersion),
            XR_VERSION_MINOR(loaderInfo->minApiVersion), XR_VERSION_MAJOR(loaderInfo->maxApiVersion),
            XR_VERSION_MINOR(loaderInfo->maxApiVersion));
    });
    return XR_SUCCESS;
}
