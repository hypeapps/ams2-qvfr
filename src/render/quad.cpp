#include "quad.h"

#include <d3d11.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "clones.h"
#include "common.h"
#include "context_hooks.h"
#include "dlaa.h"
#include "eye_consts.h"
#include "far_plane.h"
#include "fixation_depth.h"
#include "focus_cull.h"
#include "focus_geometry.h"
#include "four_views.h"
#include "framegen_source.h"
#include "fwd_rec.h"
#include "gpu.h"
#include "hook_prof.h"
#include "hooks.h"
#include "image_check.h"
#include "late_queue.h"
#include "mvr_motion.h"
#include "envmap_rate.h"
#include "mirror_rate.h"
#include "mvr_pass.h"
#include "mvr_ps.h"
#include "mvr_vs.h"
#include "nr.h"
#include "samplers.h"
#include "shots.h"
#include "sr_cb.h"
#include "sr_probe.h"
#include "sun_fx.h"
#include "taa_views.h"
#include "windscreen.h"

namespace qvfr::quad {

namespace {

using hooks::Id;
using hooks::Module;

// DLSS SR in quad views, in a proxy built with the DLSS SDK. A game started with [dlaa] mode=dlss has it from the start;
// one started with mode=dlaa turns it on at the first render scale below 1 (TurnSrOnLocked) and keeps it for the rest of
// the process, views at DLAA then at a scale of 1. Until then nothing of SR runs. Render thread (Install: before it).
bool g_srOn = false;
bool SrAtStart() {
#ifdef QVFR_HAVE_DLSS
    // DLSS in the TAA hooks scales the scene up; without them the scene would stay at the render size.
    return Cfg().dlaa && Cfg().dlaaSr && hooks::Ready(Module::Taa);
#else
    return false;
#endif
}

// Engine layout from M3 and M4.1 (docs/ams2-renderer.md), AMS2AVX.exe build aa43bd68. The g_ values come from the
// resolver (set in Install); the constants are the same on every build checked so far.
size_t g_taskCtx = 0;   // eye tasks: render context pointer
size_t g_taskView = 0;  // eye tasks: view number (int)
size_t g_ctxSlots = 0;  // render context: per view {camera, camera, main camera}
constexpr size_t kSlotSize = 0x18;
constexpr size_t kCtxCamBlock = 0x190;   // per view camera data; the camera functor fills views 0..2 once per frame
constexpr size_t kCamBlockSize = 0x1a0;
constexpr size_t kCtxQuery = 0x70c;      // per view lighting environment index (CLightingEnvManager), stride 4
// The draw queue the eye groups read (queue copy 0x9c1970): u32 count, then begin and cursor of its entries.
constexpr size_t kCtxQueueCount = 0x69c, kCtxQueueBegin = 0x6a0, kCtxQueueCursor = 0x6a8;
constexpr size_t kCtxForwardBuf = 0x820;  // the command buffer CForwardBuildCommandThread records into, null: none
constexpr int kFocusView = 2;            // the view number the focus groups run as
size_t g_appType = 0;    // app singleton: type (5 or 7..9 with a VR device)
size_t g_appVr = 0;      // app singleton: engine VR device (_BVROpen)
size_t g_vrEyeData = 0;  // VR device: per eye data (tangents, eye to head, projection), eye 0 first
size_t g_vrEyeSize = 0;
constexpr size_t kVrEyeMax = 0x200;  // room for one eye's data in the swap
constexpr size_t kEyeTangents = 0x0;     // eye data: 4 floats {b, -t, -l, r} computed from the projection (0xd6bf30)
constexpr size_t kEyeProj = 0x90;        // eye data: projection, row vectors, z forward (m20 = -OpenVR m02, m23 = 1)
constexpr size_t kCamView = 0x90;        // camera: view matrix, row vectors (+0x150 returns it times +0x110)
constexpr size_t kCamProj = 0x110;       // camera: explicit projection (set through vtable +0x210, read by +0x138/+0x150)
constexpr size_t kCamRotDirty = 0x400;   // camera: rebuild the rotation, the position (the view matrix is stale meanwhile)
constexpr size_t kCamPosDirty = 0x401;
constexpr size_t kCamProjDirty = 0x402;  // camera: 1 = rebuild the projection from FOV and aspect at the next update
constexpr size_t kMatSize = 0x40;
// Task system (M4.5, disassembly of 0xcd0cd0 and the executor 0xcd12a0): "add task" (rcx = group, rdx = task) puts
// the task into the group and writes the group to task+0x848, and the executor runs a task through vtable +0x48
// (Execute) at two call sites; state changes and dependents are handled by the executor around it. In the game
// CBeginEye and CEndEye of one eye group end up with different +0x848 after the builder (first M4.5 run), so the
// focus tasks are taken from the "add task" calls inside the builder instead.
constexpr size_t kTaskGroup = 0x848;  // only logged
constexpr int kExecuteSlot = 0x48 / 8;
constexpr size_t kMaxAdds = 1 << 16;              // "add task" calls recorded per builder call
// Vtable slot the executor asks first: true for task groups; Id::LeafIsGroup is its leaf version (xor al, al; ret).
constexpr int kIsGroupSlot = 0x28 / 8;
// A leaf's Execute ends with `jmp [vtable+0x38]`: Finish (Id::TaskFinish) sets state 4 and releases the dependents and
// the group. A skipped task must still be finished, or the group's scheduler queues it again forever (third M4.5 run).
constexpr int kFinishSlot = 0x38 / 8;
// Task groups (vtable 0x2088310) answer true and their Execute (0xcd1180) runs the children's scheduler.
// Watchdog: about two seconds of frames in which the focus groups ran but no eye was composed.
constexpr int kWatchFrames = 144;

// Eye groups in build order. CBeginEye/CEndEye::Execute pick the tonemap target and the Submit texture by view - 1,
// so every group after outer L writes into the right eye's Submit texture and outer L's stays untouched.
constexpr int kGroups = 4;
enum Group { OuterL, OuterR, FocusL, FocusR };
const char* const kGroupNames[kGroups] = {"outer L", "outer R", "focus L", "focus R"};
// Shot images: the four views at their CEndEye, then the composed eyes at Submit.
constexpr int kComposed = kGroups;  // + eye
constexpr int kShotFixed = kGroups + 2;
constexpr int kShotImages = shots::kMaxImages;  // the rest: focus's clones at the end of focus L (M7.4 diagnostics)
char g_dumpNames[kShotImages - kShotFixed][64];
ID3D11Resource* g_dumpRes[kShotImages - kShotFixed] = {};  // not referenced: released no earlier than the next frame
const char* g_shotNames[kShotImages] = {"outer_l", "outer_r", "focus_l", "focus_r", "composed_l", "composed_r"};
int g_shotCount = kShotFixed;
// The view whose camera, frustum block and lighting environment each group renders with; the focus groups replace the
// projection (camera and VR device eye data) with the focus window of that eye and, with focus culling (M9.3), the draw
// queue with one culled for that window.
constexpr int kSourceView[kGroups] = {1, 2, 1, 2};
// Rectangles filled in by SetupLocked: the focus views against their window in the outer views and in the composed
// eyes (only inside the blend band, where the composition must be the focus pixel for pixel), and the outer views
// against the whole composed eye.
shots::Pair g_shotPairs[] = {
    {FocusL, OuterL, "focus L vs outer L"},
    {FocusR, OuterR, "focus R vs outer R"},
    {OuterL, OuterR, "outer L vs outer R (reference: parallax)"},
    {FocusL, kComposed + 0, "focus L vs composed L"},
    {FocusR, kComposed + 1, "focus R vs composed R"},
    {OuterL, kComposed + 0, "outer L vs composed L"},
    {OuterR, kComposed + 1, "outer R vs composed R"},
};
constexpr int kMvrPairs = 8;  // MVR gate B7 (mvr_pass.h): two per target
shots::Pair g_allPairs[std::size(g_shotPairs) + kMvrPairs];
int g_allPairCount = 0;

// Builder patch: three eye loop iterations instead of one, and the group array moved to free stack slots
// ([rsp+0x58] is a loop temporary, so the original array has room for one group only). The original byte is the
// resolver's value; the patch adds to it.
struct PatchByte {
    Id site;
    size_t off;
    Id original;
    uint8_t add;
};
const PatchByte kPatch[] = {
    {Id::BuilderLoopCmp, 2, Id::BuilderLoopEnd, 2},           // cmp esi, 3 -> 5: views 2, 3, 4
    {Id::BuilderGroupStore, 4, Id::BuilderGroupDisp, 0x10},     // mov [rsp+rax*8+0x50], r13
    {Id::BuilderGroupLoad, 4, Id::BuilderGroupDisp, 0x10},      // mov rdx, [rsp+rax*8+0x50] (previous group)
    {Id::BuilderPostmainArray, 4, Id::BuilderGroupDisp, 0x10},  // lea rbx, [rsp+0x50] (postmain depends on every group)
};
uint8_t PatchFrom(const PatchByte& p, bool apply) {
    const uint8_t orig = (uint8_t)hooks::Value(p.original);
    return apply ? orig : (uint8_t)(orig + p.add);
}
uint8_t PatchTo(const PatchByte& p, bool apply) { return PatchFrom(p, !apply); }

std::atomic<bool> g_on{false};
std::atomic<bool> g_fault{false};
bool g_installed = false;
bool g_patched = false;
uint8_t* g_app = nullptr;  // the engine's app singleton (static object, address taken from its getter)

// Quad <-> outer only (M4.5): the executor call sites go through RunTask, which skips every task of the focus groups
// while g_skip is set. Both Submit textures then hold outer (focus R no longer overwrites the right one).
// The tasks are a sorted, immutable array published after the builder; replaced arrays are freed at VR_Shutdown.
struct SkipSet {
    std::vector<uintptr_t> tasks;  // sorted
};
bool g_execPatched = false;
std::atomic<bool> g_skip{false};
std::atomic<const SkipSet*> g_skipSet{nullptr};  // null = unknown: nothing is skipped
std::vector<const SkipSet*> g_retired;
std::atomic<uint64_t> g_skipped{0};              // tasks not executed
struct AddCall {
    void* group;
    void* task;
};
std::vector<AddCall> g_adds;  // "add task" calls of the current builder call

// Runs f under SEH. A fault stops the focus swaps for the session (Safe skips its work from then on); the detours keep
// calling the originals. With the executor patch the focus groups are skipped from then on (outer only), and the next
// builder call goes without the builder patch; without it the focus groups render the right eye like outer R.
template <class F>
void Guard(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        if (g_execPatched) g_skip = true;
        if (!g_fault.exchange(true))
            Log("ERROR: exception 0x%08lX in quad mode (%s). Focus swaps stopped for this session; %s", code, where,
                g_execPatched ? "outer only (focus groups skipped, no builder patch at the next track load)"
                              : "the focus groups render the right eye");
    }
}

template <class F>
void Safe(const char* where, F&& f) {
    if (!g_fault.load(std::memory_order_relaxed)) Guard(where, f);
}

// ---------------------------------------------------------------- state

struct Graph {
    void* begin[kGroups] = {};  // CBeginEye tasks in build order
    void* end[kGroups] = {};    // CEndEye tasks
    int begins = 0, ends = 0, bonnets = 0;
    bool unexpected = false;    // view numbers out of order or too many groups
    bool ok = false;            // four complete groups: focus swaps on
};

struct Swap {
    uint8_t* ctx = nullptr;  // null = no swap active
    int group = -1;
    uint8_t slot[kSlotSize];
    uint8_t block[kCamBlockSize];
    int32_t query = 0;
    uint8_t* vr = nullptr;  // VR device whose view 2 eye data is swapped (null = not swapped)
    uint8_t eye[kVrEyeMax];
    uint8_t* cam = nullptr;  // camera whose projection is swapped (null = not swapped)
    uint8_t camProj[kMatSize];
};

struct Run {
    double t0 = 0, t1 = 0;
    void* out = nullptr;  // texture the group's CEndEye wrote (only compared)
    bool swapped = false;     // view 2 fields taken from the source view (focus L)
    bool eyeSwapped = false;  // VR device eye data of view 2 replaced
    bool projected = false;   // focus projection in the camera and in the eye data
    uint32_t x0 = 0, y0 = 0;  // with `projected`: the focus window it rendered (grid pixels), for the composition
    focus::Eye win;           // with `projected`: that window's tangents (TakeViews)
    bool culled = false;      // the draw queue was culled for the focus window (M9.3)
    focus_cull::Result cull;
};

struct Stats {
    uint64_t frames = 0, full = 0, partial = 0, swaps = 0, eyeSwaps = 0, lateRestores = 0, outNotSubmit = 0;
    uint64_t projected = 0;   // frames with the focus projection in both focus groups
    uint64_t composed[2] = {};   // Submit per eye with the composed image
    uint64_t outerOnly[2] = {};  // without the composition: outer at the focus size (left: game texture, right: copy)
    uint64_t rightAsIs = 0;      // right eye: game texture (focus R), no outer R copy in this frame
    uint64_t outerFrames = 0;         // frames with the focus groups skipped
    uint64_t skipLeaks = 0;      // outer-only frames in which a focus group still ran (executor path not covered)
    uint64_t bySource[4] = {};   // frames with the focus groups by window source (live, held, fixed, frozen)
    uint64_t gazeLost = 0;       // the window went to the fixed center: no valid gaze for longer than gaze_hold_s
    double cpuMs[kGroups] = {};
    // Focus culling (M9.3), sums over the frames with both focus groups culled.
    uint64_t cullFrames = 0, cullOnFrames = 0;  // culled / with culling on and the focus projection in both groups
    double cullMs[2] = {};                      // gather + processor + queue copy per focus group
    double setEye = 0, setFocus[2] = {}, queueEye = 0, queueFocus[2] = {};
    // O2 step 2 (mvr_empty_queue): focus groups that got an empty draw queue, the entries taken out, groups that drew
    // their own passes (queue kept) and queues the engine refilled before CEndEye (not put back).
    uint64_t eqEmptied[2] = {}, eqEntries[2] = {}, eqOwn[2] = {}, eqRefilled = 0;
    uint64_t eqBack[2] = {}, eqLate = 0;  // back before CPostForwardBlurBuildCommandThread, only at CEndEye
    double eqWaitMs[2] = {};              // the waits for the forward recording before that
    // O2 step 3 (mvr_velocity_record_skip): focus groups whose forward recording was armed, recordings seen, velocity
    // submits kept and skipped, groups that kept the velocity sub-passes, armed groups without outer's vectors.
    uint64_t vrArmed[2] = {}, vrSeen[2] = {}, vrKept = 0, vrSkipped[2] = {}, vrOwn[2] = {}, vrNoFill = 0;
};

// Focus window for this VR session (M4.3, M7.2): the game gets the render size and the full projection (outer), the
// focus groups get the focus window of their eye. The window (geo.focusW x geo.focusH grid pixels) is the DFR or the FFR
// section, by follow_gaze at the start of the session. The game renders at the larger of the outer and the focus texture
// sizes per axis; a set whose size differs renders into clones in its own size (M7.4), or at the game size without them.
struct Focus {
    bool setupDone = false;
    bool on = false;          // geometry ready: the game got the render size
    bool engaged = false;     // the size was replaced in this session (the wrappers must stay)
    bool dfr = true;          // the window has the DFR section (else the FFR one)
    focus::Geometry geo;
    uint32_t outerW = 0, outerH = 0;    // outer texture wanted (peripheral_multiplier)
    uint32_t focusTexW = 0, focusTexH = 0;  // focus texture wanted (focus_multiplier x window)
    uint32_t gameW = 0, gameH = 0;      // size returned to the game = size of all four views without clones
    uint32_t outerOutW = 0, outerOutH = 0;  // outer L's output in the latest frame (with clones: outer's size)
    bool projFailed = false;  // engine data did not match the geometry: focus groups render the eye views
    int projMisses = 0;       // consecutive focus groups without the projection (projFailed at kProjMissLimit)
    bool missLogged = false;
    bool noCopyLogged = false;
    bool logged[kGroups] = {};
};
// About one second of frames with both focus groups failing the check; one-off misses (a camera rebuilding its
// projection right after the builder) only cost that frame's composition.
constexpr int kProjMissLimit = 144;
// Each eye group's vertical field of view in radians in the latest frame (0: not known), for any thread (ViewFovY).
std::atomic<float> g_fovY[kGroups] = {};
// An entry without eye images (WatchEyeOutputs): its device's immediate context, watched for the eye groups' outputs
// until the first one in the game's or outer's size (the standalone proxy's first Submit).
ID3D11DeviceContext* g_watchCtx = nullptr;  // referenced
std::atomic<bool> g_eyeSeen{false};

std::mutex g_m;
Graph g_graph;
int g_builderCalls = 0;
Swap g_swap;
Run g_run[kGroups];
unsigned g_began = 0, g_ended = 0;  // bit per group in the current frame
uint64_t g_frameNo = 0;
double g_frameT0 = 0;
double g_firstFocusMs = -1;
int g_detailLeft = 3;
bool g_outLogged[kGroups] = {};
Stats g_st, g_tot;
double g_lastWindowMs[kGroups] = {};  // the eye groups' CPU per full frame of the latest stats interval
bool g_shotFrame = false;
bool g_autoShotDone = false;
uint32_t g_benchShotRun = 0;  // [quad] shot_bench_s: the recording the shots below belong to
int g_benchShots = 0;         // shots taken in that recording
bool g_keyWasDown = false;
void* g_lastSubmit[2] = {};  // texture of the latest Submit per eye (only compared)
Composer g_composer;        // the entry's composition (Install)
FrameInputs g_in;           // the entry's inputs of this frame (OnFrameStart)
Focus g_focus;
// Outer R, focus L and focus R all end in the right Submit texture, so the first two are copied at their CEndEye.
// The composition takes outer L from the left Submit texture and focus R from the right one.
struct Copy {
    ID3D11Texture2D* tex = nullptr;
    bool frame = false;  // holds this frame's image
    bool failed = false;
    bool sizeLogged = false;
};
enum { CopyOuterR, CopyFocusL, kCopies };
const char* const kCopyNames[kCopies] = {"outer R", "focus L"};
Copy g_copy[kCopies];
bool g_rightLogged = false;
bool g_cloneSubmitLogged = false;
char g_noCompose[2][160] = {};  // last reason logged per eye
uint32_t g_gen = 0;             // gpu::Generation() the D3D11 objects above belong to

// Outer only: requested by the hotkey or by the watchdog; g_frameSkip is the state of the frame being recorded.
bool g_frameSkip = false;
bool g_userOuter = false;
char g_autoOuter[192] = "";  // watchdog reason (empty = none); cleared at the next builder call
int g_noComposeRun = 0;       // frames in a row with the focus groups running and no eye composed
bool g_skipLeakLogged = false;
bool g_outerKeyDown = false, g_overlayKeyDown = false, g_freezeKeyDown = false;
// Clones of the eye-size targets for the focus groups (M7.3): setting and hotkey.
bool g_clonesOn = true;
bool g_clonesCfg = true;  // Cfg().clones last seen (a reload sets g_clonesOn)
bool g_clonesKeyDown = false;
// Focus culling (M9.3): setting and hotkey; checks that fail in a row turn it off until the next builder call, an engine
// fault for the session.
bool g_cullOn = true;
bool g_cullCfg = true;
bool g_cullKeyDown = false;
std::atomic<bool> g_mvrOn{true};  // MVR gate B8 (the hotkey switches; mvr_gbuffer=1 installs it)
bool g_mvrKeyDown = false;
bool g_mvrModeKeyDown = false;
int g_mvrEarlyCfg = 0;  // Cfg().mvrEarly last seen (a reload sets the step)
bool g_mvrEarlyKeyDown = false;
bool g_mvrForwardCfg = false;  // Cfg().mvrForward last seen (a reload sets it)
bool g_mvrForwardKeyDown = false;
int g_mvrFwdDepthCfg = 3;  // Cfg().mvrForwardDepth last seen
bool g_mvrFwdDepthKeyDown = false;
bool g_mvrVelocityCfg = true;  // Cfg().mvrVelocity last seen (a reload sets it)
bool g_mvrVelocityKeyDown = false;
bool g_mvrVelSkipCfg = true;  // Cfg().mvrVelocitySkip last seen
bool g_mvrVelSkipKeyDown = false;
bool g_mvrGbufPsCfg = true;  // Cfg().mvrGbufferPs last seen
bool g_mvrGbufPsKeyDown = false;
bool g_mvrDirectCfg = true;  // Cfg().mvrDirectExtract last seen
bool g_mvrDirectKeyDown = false;
bool g_mvrNativeCfg = true;  // Cfg().mvrNativeTargets last seen
bool g_mvrNativeKeyDown = false;
bool g_mvrMsColorSkipCfg = true;  // Cfg().mvrMsColorSkip last seen
bool g_mvrMsColorSkipKeyDown = false;
bool g_mvrLiveTrackCfg = true;  // Cfg().mvrLiveTrackSkip last seen
bool g_mvrLiveTrackKeyDown = false;
bool g_mvrLtEarlyCfg = true;  // Cfg().mvrLiveTrackEarly last seen
int g_mvrLtMvrCfg = 1;       // Cfg().mvrLiveTrackMvr last seen
int g_mvrFourCfg = 0;       // Cfg().mvrFourViews last seen
bool g_mvrFourMvrCfg = true;  // Cfg().mvrFourMvr last seen
int g_mvrFwdTCfg = 2;        // Cfg().mvrForwardTransparent last seen
bool g_mvrFwdTLateCfg = true;  // Cfg().mvrForwardTransparentLate last seen

// mvr_motion's window source: mvr_pass's maps in uv.
bool MotionWindows(int eye, mvrmotion::Map* cur, mvrmotion::Map* prev, bool* fromOuter) {
    double c[4], p[4];
    if (!mvrpass::MotionWindows(eye, c, p, fromOuter)) return false;
    *cur = mvrmotion::FromClip(c[0], c[1], c[2], c[3]);
    *prev = mvrmotion::FromClip(p[0], p[1], p[2], p[3]);
    return true;
}

// mvr_pass's velocity fill (B11): mvr_motion writes into the focus velocity pass's target, except in a shot frame
// (the shot compares mvr_motion's vectors with the velocity pass's).
bool FillFocusMotion(ID3D11DeviceContext* c, int eye, ID3D11Texture2D* depth, UINT slice, ID3D11Texture2D* target,
                     const char** why) {
    if (g_shotFrame) {
        *why = "shot frame";
        return false;
    }
    return mvrmotion::FillFocus(c, eye, depth, target, dlaa::Frame(), why, slice);
}
bool g_mvrMapKeyDown = false;
bool g_mapFrame = false;  // a task map with PS resources in this frame (mvr_map_key)
bool g_mapNext = false;
// MVR forward step 1 (B9a): each eye group's CSSAORender and CPhase2Render (null when the graph has none or two).
struct EyeTasks {
    uint8_t* ssao = nullptr;
    uint8_t* phase2 = nullptr;
    uint8_t* ltBuild = nullptr;   // CLiveTrackBuildCommandThread (one per group, else none)
    uint8_t* ltRender = nullptr;  // CLiveTrackRender
};
EyeTasks g_eyeTasks[kGroups];  // under g_m, from BuildProfileLocked
int g_focusBreak = 0;  // test switch focus_break (ProjectionWindowLocked)
// Crepuscular rays and lens flares of the focus views from outer (sun_fx.h): setting and hotkey.
bool g_sunOn = true;
bool g_sunCfg = true;
bool g_sunKeyDown = false;
// Own TAA state of the focus views (taa_views.h): setting and hotkey.
bool g_taaOn = true;
bool g_taaCfg = true;
bool g_taaKeyDown = false;
bool g_motionFixCfg = true;  // Cfg().taaMotionFix last seen
bool g_motionFixKeyDown = false;
struct Cull {
    bool failed = false;  // off until the next builder call
    int misses = 0;       // focus groups in a row without culling (checks failed)
    bool missLogged = false;
    bool logged = false;  // first culled frame of this graph logged
};
Cull g_cull;
bool g_cullFault = false;
bool g_cullGeomLogged = false;  // the engine block and the eye's edges, once per session
constexpr int kCullMissLimit = 144;
constexpr float kCullMargin = 0.05f;  // focus planes pushed out by this much NDC per edge
alignas(16) uint8_t g_cullBlock[2][focus_cull::kBlockSize];  // the processor keeps a pointer until the next frame

// Debug overlay and gaze (NDC per eye from GetEyeTrackedFoveationCenter, x right, y up).
bool g_overlay = false;
bool g_overlayCfg = false;  // Cfg().overlay last seen (a reload sets g_overlay)
bool g_gazeOk = false, g_gazeFrozen = false;
float g_gaze[2][2] = {};

// DFR (M5): the focus window of each frame, placed at WaitGetPoses exit (SetGaze), before the frame's eye groups run.
// Like the mbucchia layer: on the gaze every frame, without smoothing or prediction; an invalid gaze keeps the last
// valid one for gaze_hold_s, then the window goes to the fixed center. A gaze that keeps its value (the tracker lost
// the eye, SteamVR still reports it valid) moves nothing and is only counted in frame.cpp.
struct Window {
    uint64_t frame = 0;  // g_frameNo it was placed for (0 = none)
    int src = SrcFixed;
    focus::Eye eye[2];   // frustum and focus window per eye
};
Window g_window;
bool g_follow = true;
bool g_followCfg = true;     // Cfg().followGaze last seen (a reload sets g_follow)
bool g_gazeKeyDown = false;
bool g_haveGood = false;     // a valid gaze was read in this session
double g_goodMs = 0;         // when it was read
float g_good[2][2] = {};
bool g_lost = false;         // following, but the window is at the center: no valid gaze for gaze_hold_s
int g_lostLogs = 0;          // loss and return lines logged (the rest only counted)
bool g_benchWindow = false;  // the previous frame was a benchmark frame
constexpr int kLostLogs = 10;

thread_local bool t_inBuilder = false;
thread_local int t_buildGroup = -1;
thread_local bool t_inEndEye = false;
thread_local ID3D11Resource* t_endRes = nullptr;  // referenced: the RTV may be gone once CEndEye returns

// Convergence reads (SetFixationSink): outer L's linear depth, found at its G-buffer bind (three targets, the third R32,
// as bound after the clones' and MVR's maps), read round the aim at its CEndEye.
std::atomic<FixationSink> g_fixSink{nullptr};
std::atomic<GroupsSink> g_groupsSink{nullptr};
std::mutex g_fixM;  // the aim and the far plane
bool g_fixAimValid = false;
float g_fixAim[2] = {};
float g_fixFar = farplane::kTrackFar;
struct FixStats {
    uint64_t reads = 0, noDepth = 0, failed = 0;
};
std::atomic<uint64_t> g_fixReads{0}, g_fixNoDepth{0}, g_fixFailed{0};  // since the last stats line
FixStats g_fixTot;
bool g_fixDepthLogged = false, g_fixReadLogged = false;
char g_fixWhy[96] = "";
// Outer L's group with a sink: its G-buffer bind is looked for. The engine runs its render tasks on more than one
// thread (one at a time on the immediate context), so this is not per thread.
std::atomic<bool> g_fixWatch{false};
ID3D11Texture2D* g_fixTex = nullptr;  // referenced, under g_fixM: outer L's linear depth this frame
UINT g_fixSlice = 0;
int g_fixBindLogs = 0;                // outer L's binds described in the log (the first watched frames)
uint32_t g_fixBeginTid = 0;
uint32_t g_fixMinW = 0, g_fixMinH = 0;  // outer's view: smaller G-buffers (the mirror's camera) are not the eye's

// D3D11: the game's immediate context comes from gpu::Context() (referenced there and checked at every Submit).
bool g_d3dHooked = false;

int Find(void* const* tasks, void* task) {
    for (int g = 0; g < kGroups; ++g)
        if (tasks[g] && tasks[g] == task) return g;
    return -1;
}

std::string DescribeTex(void* p) {
    char buf[128];
    ID3D11Texture2D* t = nullptr;
    if (p && SUCCEEDED(static_cast<IUnknown*>(p)->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) && t) {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        t->Release();
        snprintf(buf, sizeof(buf), "%p %ux%u fmt %d", p, d.Width, d.Height, (int)d.Format);
    } else {
        snprintf(buf, sizeof(buf), "%p (not a 2D texture)", p);
    }
    return buf;
}

// ---------------------------------------------------------------- builder patch

bool WriteByte(uint8_t* a, uint8_t v) {
    DWORD old = 0;
    if (!VirtualProtect(a, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
    *a = v;
    VirtualProtect(a, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 1);
    return true;
}

// Bytes already in the target state count as done, so a second call is harmless. A failed write puts the bytes
// written so far back: a half patch (the store at 0x60, the load at 0x50) would break the eye loop.
bool WritePatch(bool apply) {
    constexpr size_t n = std::size(kPatch);
    for (const PatchByte& p : kPatch) {
        uint8_t* a = (uint8_t*)hooks::Address(p.site);
        uint8_t from = PatchFrom(p, apply), to = PatchTo(p, apply);
        if (!a || (a[p.off] != from && a[p.off] != to)) {
            Log("Quad: builder patch not %s: %s+%zu is 0x%02X, expected 0x%02X", apply ? "applied" : "removed",
                hooks::Name(p.site), p.off, a ? a[p.off] : 0, from);
            return false;
        }
    }
    bool written[n] = {};
    size_t count = 0;
    for (size_t i = 0; i < n; ++i) {
        const PatchByte& p = kPatch[i];
        uint8_t* a = (uint8_t*)hooks::Address(p.site) + p.off;
        uint8_t to = PatchTo(p, apply);
        if (*a == to) continue;
        if (!WriteByte(a, to)) {
            Log("Quad: VirtualProtect failed at %s (error %lu); builder patch left %s", hooks::Name(p.site),
                GetLastError(), apply ? "off" : "on");
            for (size_t k = 0; k < i; ++k) {
                const PatchByte& q = kPatch[k];
                if (written[k]) WriteByte((uint8_t*)hooks::Address(q.site) + q.off, PatchFrom(q, apply));
            }
            return false;
        }
        written[i] = true;
        ++count;
    }
    Log("Quad: builder patch %s (4 bytes: eye loop for views 2..4, group array at [rsp+0x%zX])%s",
        apply ? "applied" : "removed", hooks::Value(Id::BuilderGroupDisp) + 0x10, count ? "" : ", already in place");
    return true;
}

// ---------------------------------------------------------------- executor patch (quad <-> outer only)

using ExecuteFn = void(__fastcall*)(void*);

// True when the task belongs to a focus group (binary search, no game memory read).
bool InSkipSet(uint8_t* task) {
    const SkipSet* s = g_skipSet.load(std::memory_order_acquire);
    return s && std::binary_search(s->tasks.begin(), s->tasks.end(), (uintptr_t)task);
}

// Every task Execute of the game goes through here (the thunk replaces `mov rcx, rbx; call [rax+0x48]`). The executor
// still moves a skipped task through its states and releases its dependents, so the graph completes as usual.
// For the stall watch: the last task run and the last one skipped while outer only is on.
std::atomic<uint8_t*> g_lastRun{nullptr}, g_lastSkipped{nullptr};

// Task CPU profile (M9 step 4, [debug] task_profile): the Execute time of every leaf task of the four eye groups, from
// the builder's "add task" calls like the skip set. An immutable table per graph; counters are atomics, so the log
// thread can read and reset them while the render thread runs tasks. CBeginEye and CEndEye include the proxy's work in
// their detours (view swap, focus culling, copies).
struct ProfTask {
    int group = -1;
    int order = 0;  // build order (its add-task call)
    bool begin = false;  // the group's CBeginEye: its calls are the group's frames
    bool end = false;    // the group's CEndEye
    bool fwdBuild = false;  // the group's CForwardBuildCommandThread (O2 steps 2 and 3)
    bool blurBuild = false, blurRender = false;  // the group's CPostForwardBlurBuildCommandThread, CPostForwardBlurRender
    bool liveTrack = false;  // a focus group's CLiveTrackRender (its writes are focus's live track map)
    bool track = false;      // any group's CLiveTrackRender
    mirrors::Task mirror = mirrors::Task::None;
    envmap::Task envmap = envmap::Task::None;
    char name[48] = "";
    mutable std::atomic<uint64_t> ticks{0}, calls{0};
    mutable std::atomic<uint64_t> gapTicks{0};  // render thread: from the end of its previous task to this one's start
    mutable std::atomic<uint64_t> offThread{0};  // runs on another thread than the render thread
};
struct Profile {
    std::vector<uintptr_t> tasks;  // sorted
    std::vector<uint32_t> entry;   // entry of tasks[i]
    std::unique_ptr<ProfTask[]> entries;
    size_t n = 0;
};
mirrors::Rate g_mirrors;      // the car's mirrors in every n-th frame (render thread)
int g_mirrorsCfg = 1;         // [quad] mirrors_every as last applied
bool g_mirrorsFound = false;  // the graph has each of the three mirror tasks once
envmap::Rate g_envmap;        // dynamic car reflections in every n-th frame
int g_envmapCfg = 1;          // [quad] envmap_every as last applied
bool g_envmapFound = false;   // the graph has Gather, Record, and Play envmap tasks
std::atomic<const Profile*> g_profile{nullptr};
std::vector<const Profile*> g_profRetired;
std::atomic<bool> g_profOn{false};
bool g_hookProfCfg = false;  // [debug] hook_profile as last applied
bool g_hookFastCfg = true;   // [debug] hook_fast as last applied
bool g_profCfg = false;      // [debug] task_profile as last applied
int g_mapCacheCfg = 2;       // [debug] clones_map_cache as last applied
bool g_bindSkipCfg = true;   // [debug] mvr_bind_skip as last applied
int g_stateTrackCfg = 1;     // [debug] mvr_state_track as last applied
bool g_emptyQueue = false;     // O2 step 2, [debug] mvr_empty_queue (live)
bool g_emptyQueueCfg = false;  // as last applied from the ini
// The queue a focus group emptied, put back at its CEndEye.
struct EmptiedQueue {
    uint8_t* ctx = nullptr;  // null = none
    int group = -1;
    uint32_t count = 0;
    uint64_t begin = 0, cursor = 0;
    uint32_t kept = 0;  // O3: the late objects left in it, at its front (g_lateCut holds what was there)
};
EmptiedQueue g_eq;
latequeue::Cut g_lateCut;
bool g_lateFailLogged = false, g_lateUnknownLogged = false;
bool g_eqLogged = false, g_eqFailLogged = false;
const char* g_eqWhy = "";  // the latest reason a focus group kept its queue
const char* g_eqLateWhy = "";  // the latest reason a queue came back only at CEndEye
bool g_qbOn = false, g_qbCfg = false;  // O2 step 3, [debug] queue_breakdown (live) and as last applied
unsigned g_qbWant = 0;  // groups (bits) whose next forward build logs the breakdown
bool g_vrOn = false, g_vrCfg = false;  // O2 step 3, [debug] mvr_velocity_record_skip (live) and as last applied
// An armed group got no outer vectors: off until the velocity pass gets them again for kVrResumeFrames frames in a row in
// both focus groups. After kVrMaxStops stops it stays off until the setting goes on again.
bool g_vrStopped = false;
constexpr unsigned kVrResumeFrames = 300, kVrMaxStops = 3;
unsigned g_vrStops = 0;
unsigned g_vrClean[2] = {};  // while stopped: frames in a row whose velocity pass got outer's vectors, per focus eye
bool g_vrLogged = false;
int g_vrEye = -1;                      // the focus eye armed for its forward recording
const char* g_vrWhy = "";              // the latest reason a focus group kept its velocity sub-passes
std::atomic<DWORD> g_renderTid{0};  // the thread that runs CBeginEye
thread_local int64_t t_lastEnd = 0;  // end of the latest task this thread ran (with the profile on)
// Tasks the profile does not list, run on the render thread between an eye group's CBeginEye and CEndEye: by class, the
// time from their last nested task's end (a task without nested ones: all of it, and the gap before it). With the listed
// tasks and their gaps this makes up the group's CPU time.
struct UnlistedTask {
    std::atomic<uintptr_t> vt{0};
    char name[48] = "";
    std::atomic<uint64_t> own{0}, gap{0}, calls{0};
};
constexpr int kUnlisted = 48;
UnlistedTask g_unlisted[4][kUnlisted];
thread_local int t_profGroup = -1;  // the eye group running on this thread (with the profile on)
int64_t g_qpcFreq = 0;

const ProfTask* ProfFind(uint8_t* task) {
    const Profile* p = g_profile.load(std::memory_order_acquire);
    if (!p) return nullptr;
    auto it = std::lower_bound(p->tasks.begin(), p->tasks.end(), (uintptr_t)task);
    if (it == p->tasks.end() || *it != (uintptr_t)task) return nullptr;
    return &p->entries[p->entry[it - p->tasks.begin()]];
}

void EarlyFocus(int eye, int group);
void EarlyRight();
void EarlyMap(int eye, int group);
bool TaskClassName(void* task, char* out, size_t n);

void NoteUnlisted(int group, uint8_t* task, uint64_t own, uint64_t gap) {
    uintptr_t vt = 0;
    if (group < 0 || group >= 4 || !hooks::TryRead(task, &vt, 8) || !vt) return;
    for (UnlistedTask& u : g_unlisted[group]) {
        uintptr_t have = u.vt.load(std::memory_order_acquire);
        if (!have) {
            if (!TaskClassName(task, u.name, sizeof(u.name))) snprintf(u.name, sizeof(u.name), "vtable %llX", (unsigned long long)vt);
            u.vt.store(have = vt, std::memory_order_release);
        }
        if (have != vt) continue;
        u.own.fetch_add(own, std::memory_order_relaxed);
        u.gap.fetch_add(gap, std::memory_order_relaxed);
        u.calls.fetch_add(1, std::memory_order_relaxed);
        return;
    }
}

// GPU spans of an eye group's render task (gpu.h): its begin and end span, -1 for none.
struct TaskSpans {
    int begin = -1, end = -1;
};
TaskSpans SpansOf(uint8_t* task, const ProfTask* prof) {
    if (!prof || prof->group < OuterL || prof->group > FocusR || !gpu::Enabled()) return {};
    const int g = prof->group - OuterL;
    if (prof->track) return {gpu::LtOuterL + g, gpu::LtOuterL + g};
    switch (mvrpass::KindOf(task)) {
    case mvrpass::Kind::Phase1: return {gpu::P1OuterL + g, gpu::P1OuterL + g};
    case mvrpass::Kind::Ssao: return {gpu::LitOuterL + g, -1};
    case mvrpass::Kind::Phase2: return {-1, gpu::LitOuterL + g};
    case mvrpass::Kind::Phase3: return {gpu::P3OuterL + g, gpu::P3OuterL + g};
    default: return {};
    }
}

// O2 step 2 (docs/mvr_optimizations.md), [debug] mvr_empty_queue (diagnosis, live): a focus group whose G-buffer,
// SSAO, lights and forward all come from outer's passes in this frame gets an empty draw queue right before its
// CForwardBuildCommandThread, so focus's forward and velocity pass record no objects (focus loses its transparent
// objects: a measurement only). The queue copy clears it the same way (count 0, cursor at begin); the entries stay in
// memory and the count and the cursor go back before the group's CPostForwardBlurBuildCommandThread (QueueBack), at the
// latest at its CEndEye, unless the engine refilled the queue by then.
void EmptyQueueLocked(int group) {
    if (group < FocusL || group > FocusR || g_fault.load(std::memory_order_relaxed)) return;
    const int eye = group - FocusL;
    // O3: outer's CForwardRender drew focus's transparent objects into its clones in this frame
    const bool o3 = !mvrpass::TransparentFromOuterWhy(eye);
    if (!g_emptyQueue && !o3) return;
    const char* why = mvrpass::FromOuterWhy(eye);
    if (!why && (!g_swap.ctx || g_swap.group != group)) why = "no view swap in the group";
    if (!why && g_eq.ctx) why = "an earlier queue not put back yet";
    if (why) {
        ++g_st.eqOwn[eye];
        g_eqWhy = why;
        return;
    }
    uint8_t* ctx = g_swap.ctx;
    uint32_t count = 0;
    uint64_t begin = 0, cursor = 0;
    const bool read = hooks::TryRead(ctx + kCtxQueueCount, &count, 4) &&
                      hooks::TryRead(ctx + kCtxQueueBegin, &begin, 8) &&
                      hooks::TryRead(ctx + kCtxQueueCursor, &cursor, 8);
    const uint64_t bytes = cursor - begin;
    if (!read || !begin || cursor < begin || (count && (bytes % count || bytes / count < 8 || bytes / count > 64)) ||
        (!count && bytes)) {
        ++g_st.eqOwn[eye];
        g_eqWhy = "the draw queue does not look like count, begin, cursor";
        if (!g_eqFailLogged) {
            g_eqFailLogged = true;
            Log("Quad: WARNING: %s draw queue left as it is (frame %llu): count %u, begin 0x%llX, cursor 0x%llX",
                kGroupNames[group], (unsigned long long)g_frameNo, count, (unsigned long long)begin,
                (unsigned long long)cursor);
        }
        return;
    }
    g_lateCut = latequeue::Cut{};
    if (o3 && count && mvrpass::GetForwardTransparentLate()) {
        // Outer's view 1 is in focus's clones already, so a full queue would draw its objects twice: on a failure the
        // queue goes empty and the next frames with low-resolution objects stay with the focus group.
        if (bytes != count * sizeof(latequeue::Entry) || !latequeue::CutToLate(begin, count, g_lateCut)) {
            g_lateCut = latequeue::Cut{};
            mvrpass::SetForwardTransparentLate(false);
            if (!g_lateFailLogged) {
                g_lateFailLogged = true;
                Log("Quad: WARNING: %s draw queue's late objects not readable (frame %llu, %u entries of %llu B); "
                    "mvr_forward_transparent_late off",
                    kGroupNames[group], (unsigned long long)g_frameNo, count, (unsigned long long)(bytes / count));
            }
        } else if (g_lateCut.unknown && !g_lateUnknownLogged) {
            g_lateUnknownLogged = true;
            Log("Quad: WARNING: %s draw queue has %u of %u objects of an unknown type (not kept for focus)",
                kGroupNames[group], g_lateCut.unknown, count);
        }
    }
    g_eq = {ctx, group, count, begin, cursor, g_lateCut.kept};
    *(uint32_t*)(ctx + kCtxQueueCount) = g_lateCut.kept;
    *(uint64_t*)(ctx + kCtxQueueCursor) = begin + g_lateCut.kept * sizeof(latequeue::Entry);
    if (o3) mvrpass::TransparentFocus(eye, true, false, g_lateCut.kept, g_lateCut.low);
    ++g_st.eqEmptied[eye];
    g_st.eqEntries[eye] += count;
    if (!g_eqLogged) {
        g_eqLogged = true;
        Log("Quad: %s draw queue emptied before CForwardBuildCommandThread (frame %llu): %u entries of %llu B (%s)",
            kGroupNames[group], (unsigned long long)g_frameNo, count, (unsigned long long)(count ? bytes / count : 0),
            o3 ? "O3: outer's CForwardRender drew focus's transparent objects"
               : "O2 step 2, mvr_empty_queue: focus draws no transparent objects");
    }
}

// O2 step 3 (diagnosis), [debug] queue_breakdown: the draw queue a forward pass records from, by kind. An entry
// (queue copy 0x9c1970, leaf 0x15c6030) is {u16 layer, u16 0, u32 pad, object*, u64 param}; the forward pass
// (0x9cf790) walks the queue once per sub-pass and picks entries by the object's virtual +0xa0 (type 3 or not) and
// the object's flags +0x10 bit 35. Kinds: object vtable (RVA in the exe), layer, flags +0x10 bits 35 and 8 and the
// object's stage-0 skip byte +0x4b (device submit 0x15dbd50). The vtables' +0xa0 is read in Ghidra afterwards.
void QueueBreakdownLocked(uint8_t* ctx, int group) {
    uint32_t count = 0;
    uint64_t begin = 0, cursor = 0;
    if (!hooks::TryRead(ctx + kCtxQueueCount, &count, 4) || !hooks::TryRead(ctx + kCtxQueueBegin, &begin, 8) ||
        !hooks::TryRead(ctx + kCtxQueueCursor, &cursor, 8) || cursor < begin || (cursor - begin) / 24 != count ||
        (cursor - begin) % 24 || count > 100000) {
        Log("Quad queue breakdown (%s, frame %llu): queue not readable (count %u, begin 0x%llX, cursor 0x%llX)",
            kGroupNames[group], (unsigned long long)g_frameNo, count, (unsigned long long)begin,
            (unsigned long long)cursor);
        return;
    }
    struct Entry {
        uint16_t layer, zero;
        uint32_t pad;
        uint64_t obj, param;
    };
    std::vector<Entry> q(count);
    if (count && !hooks::TryRead((const void*)begin, q.data(), count * sizeof(Entry))) {
        Log("Quad queue breakdown (%s): entries not readable", kGroupNames[group]);
        return;
    }
    const uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
    std::map<uint64_t, uint32_t> kinds;  // key: vtable RVA << 32 | layer << 8 | bits
    std::unordered_set<uint64_t> objects;
    uint32_t bad = 0, b35 = 0, b8 = 0, skip0 = 0;
    for (const Entry& e : q) {
        uint8_t o[0x50];
        if (!e.obj || !hooks::TryRead((const void*)e.obj, o, sizeof(o))) {
            ++bad;
            continue;
        }
        objects.insert(e.obj);
        uint64_t vt, flags;
        memcpy(&vt, o, 8);
        memcpy(&flags, o + 0x10, 8);
        const uint32_t rva = vt >= base && vt - base < 0x80000000ull ? (uint32_t)(vt - base) : 0xffffffffu;
        const unsigned bits = (unsigned)((flags >> 35) & 1) | (unsigned)((flags >> 8) & 1) << 1 | (o[0x4b] ? 4u : 0u);
        b35 += bits & 1;
        b8 += (bits >> 1) & 1;
        skip0 += (bits >> 2) & 1;
        ++kinds[(uint64_t)rva << 32 | (uint64_t)e.layer << 8 | bits];
    }
    std::vector<std::pair<uint64_t, uint32_t>> v(kinds.begin(), kinds.end());
    std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    Log("Quad queue breakdown (%s, frame %llu): %u entries, %zu objects, %zu kinds, unreadable %u; flags +0x10 bit 35 "
        "%u, bit 8 %u, skip byte +0x4b %u; kinds as vtable/layer/bits (1 = bit 35, 2 = bit 8, 4 = +0x4b): count",
        kGroupNames[group], (unsigned long long)g_frameNo, count, objects.size(), v.size(), bad, b35, b8, skip0);
    char line[1024];
    size_t len = 0;
    int n = 0;
    for (size_t i = 0; i < v.size() && i < 48; ++i) {
        const uint64_t k = v[i].first;
        len += snprintf(line + len, sizeof(line) - len, "%s0x%X/%u/%u: %u", n ? ", " : "", (unsigned)(k >> 32),
                        (unsigned)((k >> 8) & 0xffff), (unsigned)(k & 0xff), v[i].second);
        if (++n == 8 || i + 1 == v.size() || i + 1 == 48) {
            Log("Quad queue breakdown (%s):   %s", kGroupNames[group], line);
            len = 0;
            n = 0;
        }
    }
}

// O2 step 3, [debug] mvr_velocity_record_skip (live): a focus group whose G-buffer, forward and velocity come from
// outer in this frame (B11 filled the velocity pass from outer in the previous frame too, and this frame's settings
// still let it fill) has its forward recording armed: its velocity sub-passes submit only until the first draw
// (fwd_rec.h). Checked at the group's CEndEye.
void VelocityRecordLocked(int group) {
    if (group < FocusL || group > FocusR) return;
    const int eye = group - FocusL;
    if (!g_vrOn || g_fault.load(std::memory_order_relaxed)) return;
    if (g_vrStopped && g_vrStops < kVrMaxStops) {
        g_vrClean[eye] = mvrpass::VelocityFilled(eye, true) ? g_vrClean[eye] + 1 : 0;
        if (g_vrClean[0] >= kVrResumeFrames && g_vrClean[1] >= kVrResumeFrames) {
            g_vrStopped = false;
            Log("Quad: mvr_velocity_record_skip on again (frame %llu): focus's velocity passes got outer's vectors for "
                "%u frames in a row (stop %u of %u)",
                (unsigned long long)g_frameNo, kVrResumeFrames, g_vrStops, kVrMaxStops);
        }
    }
    const char* why = g_vrStopped ? "stopped: an armed group got no outer vectors" : mvrpass::FromOuterWhy(eye);
    // A live switch at this frame's start (forward depth mode, B10, B11) leaves this frame's velocity pass without
    // outer's vectors although the previous one had them.
    if (!why) why = mvrpass::VelocityFillWhy();
    if (!why && !mvrmotion::Enabled()) why = "mvr_velocity off";
    if (!why && !mvrpass::VelocityFilled(eye, true)) why = "the velocity pass did not get outer's vectors last frame";
    // The frame of a switch to the game's TAA (DLAA hotkey): no DLSS evaluation stores outer's vectors for the fill.
    if (!why && !dlaa::DlssNow()) why = "DLSS does not run in this frame (no copy of outer's vectors)";
    // A shot frame: FillFocusMotion leaves the velocity pass to the engine (the shot compares both).
    if (!why && g_shotFrame) why = "shot frame (the velocity pass draws its own)";
    if (g_vrEye >= 0) {  // a group whose CEndEye did not end its arming
        fwdrec::Disarm();
        g_vrEye = -1;
    }
    if (!why && !fwdrec::Arm(eye, &why) && !why) why = "not armed";
    if (why) {
        ++g_st.vrOwn[eye];
        g_vrWhy = why;
        return;
    }
    g_vrEye = eye;
    ++g_st.vrArmed[eye];
}

// At a focus group's CEndEye: what its armed recording did. Velocity submits skipped while the velocity pass did not
// get outer's vectors would leave focus without motion vectors: the skip stops until the setting goes on again.
void VelocityRecordEndLocked(int group) {
    if (g_vrEye < 0 || group != FocusL + g_vrEye) return;
    const int eye = g_vrEye;
    g_vrEye = -1;
    const fwdrec::Result r = fwdrec::Disarm();
    if (!r.armed) return;
    if (r.seen) ++g_st.vrSeen[eye];
    g_st.vrKept += r.kept;
    g_st.vrSkipped[eye] += r.skipped;
    const bool filled = mvrpass::VelocityFilled(eye, false);
    if (r.skipped && !filled) {
        ++g_st.vrNoFill;
        if (!g_vrStopped) {
            g_vrStopped = true;
            g_vrClean[0] = g_vrClean[1] = 0;
            ++g_vrStops;
            Log("Quad: WARNING: %s skipped %u velocity submits of its forward recording, but its velocity pass did not "
                "get outer's vectors (frame %llu, %u kept, %u recorded); mvr_velocity_record_skip stopped %s (stop %u of "
                "%u)",
                kGroupNames[group], r.skipped, (unsigned long long)g_frameNo, r.kept, r.drew,
                g_vrStops < kVrMaxStops ? "until the velocity passes get outer's vectors again"
                                        : "until it is set on again",
                g_vrStops, kVrMaxStops);
        }
    }
    if (!g_vrLogged && r.seen) {
        g_vrLogged = true;
        Log("Quad: %s forward recording without its velocity sub-passes (frame %llu): velocity submits kept %u (recorded "
            "%u), skipped %u; velocity pass from outer %s",
            kGroupNames[group], (unsigned long long)g_frameNo, r.kept, r.drew, r.skipped, filled ? "yes" : "NO");
    }
}

// A CForwardBuildCommandThread is about to run: the breakdown when one is due, then the empty queue and the velocity
// recording skip (focus groups).
void ForwardBuild(uint8_t* task, int group) {
    std::lock_guard lock(g_m);
    if (g_qbOn && group >= OuterL && group <= FocusR && (g_qbWant & (1u << group))) {
        g_qbWant &= ~(1u << group);
        uint8_t* ctx = nullptr;
        if (hooks::TryRead(task + g_taskCtx, &ctx, 8) && ctx) QueueBreakdownLocked(ctx, group);
    }
    EmptyQueueLocked(group);
    VelocityRecordLocked(group);
}

// The queue EmptyQueueLocked cleared gets its count and cursor back (QueueBack; at a focus group's CEndEye at the latest).
void EmptyQueueRestoreLocked(int group) {
    EmptiedQueue& q = g_eq;
    if (!q.ctx || q.group != group) return;
    uint32_t count = ~0u;
    uint64_t begin = 0, cursor = 0;
    if (hooks::TryRead(q.ctx + kCtxQueueCount, &count, 4) && hooks::TryRead(q.ctx + kCtxQueueBegin, &begin, 8) &&
        hooks::TryRead(q.ctx + kCtxQueueCursor, &cursor, 8) && count == q.kept && begin == q.begin &&
        cursor == q.begin + q.kept * sizeof(latequeue::Entry)) {
        latequeue::PutBack(q.begin, g_lateCut);
        *(uint64_t*)(q.ctx + kCtxQueueCursor) = q.cursor;
        *(uint32_t*)(q.ctx + kCtxQueueCount) = q.count;
    } else {
        ++g_st.eqRefilled;
    }
    q = EmptiedQueue{};
}

bool WaitEngineIdle(uint8_t* ctx, const char** why, double* waitedMs);

// Right before a focus group's CPostForwardBlurBuildCommandThread, or (render) its CPostForwardBlurRender. The forward
// recording is the one that must not see the whole queue; the recording of CPostForwardBlurRender walks the same queue for
// objects that only this pass draws (flags +0x10 bits 12 and 41: the glow of lights), so the queue comes back between the
// two, once the workers have read it. Without the engine's command buffers both render tasks walk the queue themselves:
// it comes back before the second one.
void QueueBack(int group, bool render) {
    uint8_t* ctx = nullptr;
    {
        std::lock_guard lock(g_m);
        if (g_eq.ctx && g_eq.group == group) ctx = g_eq.ctx;
    }
    uint64_t buf = 0;
    if (!ctx || !hooks::TryRead(ctx + kCtxForwardBuf, &buf, 8) || (buf == 0) != render) return;
    const char* why = nullptr;
    double waited = 0;
    const bool idle = render || WaitEngineIdle(ctx, &why, &waited);  // not under the lock: the workers' hooks may take it
    std::lock_guard lock(g_m);
    const int eye = group - FocusL;
    g_st.eqWaitMs[eye] += waited;
    if (idle) {
        EmptyQueueRestoreLocked(group);
        ++g_st.eqBack[eye];
        return;
    }
    ++g_st.eqLate;
    g_eqLateWhy = why ? why : "the engine's workers busy";
}

void __fastcall RunTask(uint8_t* task) {
    hookprof::Scope hprof(hookprof::KTask);
    if (g_skip.load(std::memory_order_relaxed)) {
        if (InSkipSet(task)) {
            g_skipped.fetch_add(1, std::memory_order_relaxed);
            g_lastSkipped.store(task, std::memory_order_relaxed);
            hookprof::Orig o;
            (*(ExecuteFn**)task)[kFinishSlot](task);  // what the skipped Execute would have ended with
            return;
        }
        g_lastRun.store(task, std::memory_order_relaxed);
    }
    const bool profOn = g_profOn.load(std::memory_order_relaxed);
    const bool mvr = mvrpass::On();
    const bool eyeProbe = eyeconsts::Probing();
    const ProfTask* prof = profOn || mvr || eyeProbe || g_mirrors.On() || g_envmap.On() ? ProfFind(task) : nullptr;
    if (prof && prof->mirror != mirrors::Task::None && g_mirrors.Skip(prof->mirror, g_frameNo)) {
        hookprof::Orig o;
        (*(ExecuteFn**)task)[kFinishSlot](task);
        return;
    }
    if (g_envmap.On() && prof && prof->envmap != envmap::Task::None &&
        g_envmap.Skip(prof->envmap, g_frameNo,
                      g_mirrors.Every() == 2 && g_mirrorsFound && g_mirrors.ActiveOn(g_frameNo),
                      g_mirrors.SkippedOn(g_frameNo))) {
        hookprof::Orig o;
        (*(ExecuteFn**)task)[kFinishSlot](task);
        return;
    }
    // MVR forward step 1 (B9a): focus L's SSAO and lights right before outer L's forward pass; with the live forward
    // pass (B9d) focus R's before outer R's too (EarlyWanted decides).
    if (mvr && prof && (prof->group == OuterL || prof->group == OuterR) &&
        mvrpass::KindOf(task) == mvrpass::Kind::Phase3) {
        hookprof::Orig o;  // the moved focus tasks (their D3D11 detours count on their own)
        EarlyFocus(prof->group - OuterL, prof->group);
        if (prof->group == OuterL && mvrpass::FourLightsWanted()) {  // outer L's forward pass draws the right eye too
            EarlyFocus(1, OuterL);
            EarlyRight();
        }
    }
    // Focus's live track map right before outer's G-buffer pass (EarlyMap).
    if (mvr && prof && (prof->group == OuterL || prof->group == OuterR) &&
        mvrpass::KindOf(task) == mvrpass::Kind::Phase1) {
        hookprof::Orig o;
        EarlyMap(prof->group - OuterL, prof->group);
        if (prof->group == OuterL && mvrpass::FourMapOfR()) EarlyMap(1, OuterL);  // outer L's passes draw focus R too
    }
    const TaskSpans spans = mvr ? SpansOf(task, prof) : TaskSpans{};
    if (spans.begin >= 0) gpu::SpanBegin((gpu::Span)spans.begin);
    if (mvr && prof && prof->fwdBuild) ForwardBuild(task, prof->group);
    if (prof && prof->group >= FocusL && (prof->blurBuild || prof->blurRender)) QueueBack(prof->group, prof->blurRender);
    // MVR gate B8: a focus group's G-buffer tasks are skipped when outer's pass drew its G-buffer (B9a: and its SSAO
    // and lights after an early run).
    if (mvr && mvrpass::BeforeTask(task, prof ? prof->group : -1)) {
        hookprof::Orig o;
        (*(ExecuteFn**)task)[kFinishSlot](task);
        if (spans.end >= 0) gpu::SpanEnd((gpu::Span)spans.end);
        return;
    }
    // Task map of a shot frame: what each task of the eye groups draws and binds.
    const bool map = mvr && prof && (g_shotFrame || g_mapFrame) &&
                     GetCurrentThreadId() == g_renderTid.load(std::memory_order_relaxed);
    if (map) mvrpass::TaskMapBegin(kGroupNames[prof->group], prof->name, g_mapFrame);
    LARGE_INTEGER t0{}, t1{};
    if (profOn) QueryPerformanceCounter(&t0);
    const ProfTask* lt = prof ? prof : ProfFind(task);
    const bool liveTrack = lt && lt->liveTrack;
    if (liveTrack) clones::LiveTrackTask(true);
    const bool eyeTask = eyeProbe && prof && (prof->group == OuterL || prof->group == OuterR) &&
                         GetCurrentThreadId() == g_renderTid.load(std::memory_order_relaxed);
    if (eyeTask) eyeconsts::TaskBegin(prof->group - OuterL, prof->name);
    {
        hookprof::Orig o;
        (*(ExecuteFn**)task)[kExecuteSlot](task);
    }
    if (eyeTask) eyeconsts::TaskEnd();
    if (liveTrack) clones::LiveTrackTask(false);
    if (map) mvrpass::TaskMapEnd();
    if (mvr) mvrpass::AfterTask(task);
    if (spans.end >= 0) gpu::SpanEnd((gpu::Span)spans.end);
    if (profOn) {
        QueryPerformanceCounter(&t1);
        if (prof) {
            prof->ticks.fetch_add((uint64_t)(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
            prof->calls.fetch_add(1, std::memory_order_relaxed);
            if (GetCurrentThreadId() != g_renderTid.load(std::memory_order_relaxed)) {
                prof->offThread.fetch_add(1, std::memory_order_relaxed);
            } else if (t_lastEnd) {
                // A gap longer than 20 ms is a frame break (menu, loading), not work between two tasks.
                const int64_t gap = t0.QuadPart - t_lastEnd;
                if (gap > 0 && gap < g_qpcFreq / 50) prof->gapTicks.fetch_add((uint64_t)gap, std::memory_order_relaxed);
            }
            if (prof->begin) t_profGroup = prof->group;
            if (prof->end) t_profGroup = -1;
        } else if (t_profGroup >= 0) {
            const bool nested = t_lastEnd > t0.QuadPart;  // tasks ran inside it
            NoteUnlisted(t_profGroup, task, (uint64_t)(t1.QuadPart - (nested ? t_lastEnd : t0.QuadPart)),
                         nested || t_lastEnd <= 0 ? 0 : (uint64_t)(t0.QuadPart - t_lastEnd));
        }
        t_lastEnd = t1.QuadPart;  // nested tasks first, then their group: the group's end wins
    }
}

const Id kExecSites[] = {Id::ExecCallA, Id::ExecCallB};
const uint8_t kExecOrig[6] = {0x48, 0x8B, 0xCB, 0xFF, 0x50, 0x48};  // mov rcx, rbx; call [rax+0x48]
uint8_t* g_thunk = nullptr;

// The thunk is called with rbx = task and a 16-byte aligned stack minus the return address:
//   sub rsp, 0x28; mov rcx, rbx; mov rax, RunTask; call rax; add rsp, 0x28; ret
// It lives within rel32 reach of the exe, with unwind data, so exceptions and stack walks pass through it.
uint8_t* MakeThunk(uintptr_t around) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    uint8_t* page = nullptr;
    for (uintptr_t d = gran; d < 0x7000'0000 && !page; d += gran) {
        for (int s = 0; s < 2 && !page; ++s) {
            if (!s && around < d) continue;
            uintptr_t a = (s ? around + d : around - d) & ~(gran - 1);
            page = (uint8_t*)VirtualAlloc((void*)a, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        }
    }
    if (!page) return nullptr;
    uint8_t code[24] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0xCB, 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
                        0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28, 0xC3};
    const uint64_t fn = (uint64_t)&RunTask;
    memcpy(code + 9, &fn, 8);
    memcpy(page, code, sizeof(code));
    // UNWIND_INFO at +32: version 1, prolog 4 bytes, one code: at +4 UWOP_ALLOC_SMALL (0x28 = (4 + 1) * 8).
    const uint8_t unwind[8] = {0x01, 0x04, 0x01, 0x00, 0x04, 0x42, 0x00, 0x00};
    memcpy(page + 32, unwind, sizeof(unwind));
    auto* rf = (RUNTIME_FUNCTION*)(page + 48);
    rf->BeginAddress = 0;
    rf->EndAddress = sizeof(code);
    rf->UnwindData = 32;
    DWORD old = 0;
    if (!VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old) || !RtlAddFunctionTable(rf, 1, (DWORD64)page)) {
        VirtualFree(page, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 4096);
    return page;
}

// Six bytes per site as one 8-byte store (both sites sit inside a cache line), so a thread running the executor sees
// either the old or the new instruction pair.
bool WriteSite(uint8_t* a, const uint8_t* bytes6) {
    DWORD old = 0;
    if (!VirtualProtect(a, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    uint64_t v = 0;
    memcpy(&v, a, 8);
    memcpy(&v, bytes6, 6);
    if (((uintptr_t)a & 63) <= 56)
        *(volatile uint64_t*)a = v;
    else
        memcpy(a, &v, 8);
    VirtualProtect(a, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 8);
    return true;
}

// Once per process; the patch stays (RunTask only forwards while nothing is skipped).
bool PatchExecutor() {
    uint8_t* site[std::size(kExecSites)] = {};
    for (size_t i = 0; i < std::size(kExecSites); ++i) {
        site[i] = (uint8_t*)hooks::Address(kExecSites[i]);
        if (!site[i] || memcmp(site[i], kExecOrig, 6) != 0) {
            Log("Quad: executor site %s does not match; no quad <-> outer only switch", hooks::Name(kExecSites[i]));
            return false;
        }
    }
    g_thunk = MakeThunk((uintptr_t)site[0]);
    if (!g_thunk) {
        Log("Quad: no memory for the executor thunk near the exe (error %lu); no quad <-> outer only switch",
            GetLastError());
        return false;
    }
    for (size_t i = 0; i < std::size(kExecSites); ++i) {
        const int64_t rel = (int64_t)g_thunk - (int64_t)(site[i] + 5);
        uint8_t call[6] = {0xE8, 0, 0, 0, 0, 0x90};
        const int32_t rel32 = (int32_t)rel;
        memcpy(call + 1, &rel32, 4);
        if (rel != rel32 || !WriteSite(site[i], call)) {
            for (size_t k = 0; k < i; ++k) WriteSite(site[k], kExecOrig);
            Log("Quad: executor site %s not patched (thunk %p out of reach or VirtualProtect error %lu); no quad <-> "
                "outer only switch", hooks::Name(kExecSites[i]), (void*)g_thunk, GetLastError());
            return false;
        }
    }
    Log("Quad: task executor patched (2 call sites -> filter thunk %p); quad <-> outer only available", (void*)g_thunk);
    return true;
}

void PublishSkipSet(const SkipSet* s) {
    if (const SkipSet* old = g_skipSet.exchange(s)) g_retired.push_back(old);  // a reader may still be in it
}

void PublishProfile(const Profile* p) {
    if (const Profile* old = g_profile.exchange(p)) g_profRetired.push_back(old);  // a reader may still be in it
}

void ClearGroups() {
    PublishSkipSet(nullptr);
    PublishProfile(nullptr);
    for (EyeTasks& e : g_eyeTasks) e = EyeTasks{};
}

using TaskNameFn = const char*(__fastcall*)(void*);

void NameTask(ProfTask& e) {
    e.fwdBuild = !strcmp(e.name, "CForwardBuildCommandThread");
    e.blurBuild = !strcmp(e.name, "CPostForwardBlurBuildCommandThread");
    e.blurRender = !strcmp(e.name, "CPostForwardBlurRender");
    e.track = !strcmp(e.name, "CLiveTrackRender");
    e.liveTrack = e.group >= FocusL && e.track;
}
// The task's class name from vtable +0x30 (the executor calls it before Execute), under SEH.
bool TaskClassName(void* task, char* out, size_t n) {
    out[0] = 0;
    __try {
        const char* s = (*(TaskNameFn**)task)[0x30 / 8](task);
        if (!s) return false;
        size_t i = 0;
        for (; i + 1 < n && s[i]; ++i) out[i] = s[i];
        out[i] = 0;
        return i > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
}

// After a builder call: the leaf tasks of each eye group, from the groups its CBeginEye and CEndEye were added to and
// the groups inside them. Outer L's CBeginEye sits in preMain, so outer L also gets the once-per-frame tasks; a task in
// several closures goes to the most specific group (focus R, focus L, outer R, then outer L).
void BuildProfileLocked() {
    PublishProfile(nullptr);
    if (!g_execPatched || !g_graph.ok) return;
    auto groupOf = [](void* task) -> void* {
        for (const AddCall& a : g_adds)
            if (a.task == task) return a.group;
        return nullptr;
    };
    std::unordered_set<void*> member[kGroups];
    for (int g = 0; g < kGroups; ++g) {
        std::unordered_set<void*>& m = member[g];
        for (void* t : {g_graph.begin[g], g_graph.end[g]}) {
            m.insert(t);
            if (void* grp = groupOf(t)) m.insert(grp);
        }
        for (bool grew = true; grew;) {
            grew = false;
            for (const AddCall& a : g_adds)
                if (m.count(a.group) && m.insert(a.task).second) grew = true;
        }
    }
    auto* p = new Profile;
    std::unordered_set<void*> taken;
    struct Item {
        void* task;
        int group, order;
    };
    std::vector<Item> items;
    const int pick[kGroups] = {FocusR, FocusL, OuterR, OuterL};
    for (int g : pick)
        for (size_t i = 0; i < g_adds.size(); ++i) {
            void* t = g_adds[i].task;
            if (!member[g].count(t) || taken.count(t)) continue;
            uintptr_t vt = 0, slot = 0;
            if (!hooks::TryRead(t, &vt, 8) || !hooks::TryRead((void*)(vt + kIsGroupSlot * 8), &slot, 8) ||
                slot != hooks::Address(Id::LeafIsGroup))
                continue;  // groups: their Execute runs the children, which are timed themselves
            taken.insert(t);
            items.push_back({t, g, (int)i});
        }
    // CBeginEye and CEndEye always belong to their own group (outer L's CBeginEye also sits in preMain's closure).
    for (int g = 0; g < kGroups; ++g)
        for (void* t : {g_graph.begin[g], g_graph.end[g]})
            if (!taken.count(t)) {
                taken.insert(t);
                items.push_back({t, g, -1});
            }
    for (EyeTasks& e : g_eyeTasks) e = EyeTasks{};
    bool twice[kGroups] = {};
    for (const Item& it : items) {
        const mvrpass::Kind k = mvrpass::KindOf((uint8_t*)it.task);
        uint8_t** slot = k == mvrpass::Kind::Ssao ? &g_eyeTasks[it.group].ssao
                         : k == mvrpass::Kind::Phase2 ? &g_eyeTasks[it.group].phase2 : nullptr;
        if (!slot) continue;
        if (*slot) twice[it.group] = true;
        *slot = (uint8_t*)it.task;
    }
    for (int g = 0; g < kGroups; ++g)
        if (twice[g]) g_eyeTasks[g] = EyeTasks{};  // not one task of each: no early run for that group
    p->n = items.size();
    p->entries = std::make_unique<ProfTask[]>(p->n);
    size_t count[kGroups] = {};
    for (size_t i = 0; i < p->n; ++i) {
        ProfTask& e = p->entries[i];
        e.group = items[i].group;
        e.order = items[i].order;
        e.begin = items[i].task == g_graph.begin[e.group];
        e.end = items[i].task == g_graph.end[e.group];
        if (!TaskClassName(items[i].task, e.name, sizeof(e.name)))
            snprintf(e.name, sizeof(e.name), "task@%p", items[i].task);
        NameTask(e);
        e.mirror = mirrors::TaskOf(e.name);
        e.envmap = envmap::TaskOf(e.name);
        ++count[e.group];
    }
    g_mirrors.Restart();
    unsigned mirrorTasks[4] = {};
    for (size_t i = 0; i < p->n; ++i) ++mirrorTasks[(int)p->entries[i].mirror];
    g_mirrorsFound = mirrorTasks[1] == 1 && mirrorTasks[2] == 1 && mirrorTasks[3] == 1;
    if (!g_mirrorsFound)  // not the three tasks this was written for: they run as they are
        for (size_t i = 0; i < p->n; ++i) p->entries[i].mirror = mirrors::Task::None;
    g_envmap.Restart();
    unsigned envmapTasks[4] = {};
    for (size_t i = 0; i < p->n; ++i) ++envmapTasks[(int)p->entries[i].envmap];
    g_envmapFound = envmapTasks[1] == 1 && envmapTasks[2] >= 1 && envmapTasks[3] >= 1;
    if (!g_envmapFound)
        for (size_t i = 0; i < p->n; ++i) p->entries[i].envmap = envmap::Task::None;
    // MVR forward (B9d): the focus groups' CPhase3BuildCommandThread is skipped with their CPhase3Render (the pair
    // records and replays the group's buffers); its vtable by class name.
    uintptr_t build3 = 0;
    for (size_t i = 0; i < p->n && !build3; ++i)
        if (p->entries[i].group >= FocusL && !strcmp(p->entries[i].name, "CPhase3BuildCommandThread"))
            hooks::TryRead(items[i].task, &build3, 8);
    mvrpass::SetPhase3BuildVtable(build3);
    // B19: the focus groups' CLiveTrackRender and CLiveTrackBuildCommandThread (skipped when focus reads outer's map).
    uintptr_t ltRender = 0, ltBuild = 0;
    bool ltTwice[kGroups] = {};
    for (size_t i = 0; i < p->n; ++i) {
        if (p->entries[i].group < FocusL) continue;
        const bool render = !strcmp(p->entries[i].name, "CLiveTrackRender");
        const bool build = !render && !strcmp(p->entries[i].name, "CLiveTrackBuildCommandThread");
        if (!render && !build) continue;
        if (render && !ltRender) hooks::TryRead(items[i].task, &ltRender, 8);
        if (build && !ltBuild) hooks::TryRead(items[i].task, &ltBuild, 8);
        // The focus group's pair for its early map (EarlyMap)
        uint8_t*& slot = render ? g_eyeTasks[p->entries[i].group].ltRender : g_eyeTasks[p->entries[i].group].ltBuild;
        if (slot) ltTwice[p->entries[i].group] = true;
        slot = (uint8_t*)items[i].task;
    }
    for (int g = 0; g < kGroups; ++g)
        if (ltTwice[g]) g_eyeTasks[g].ltBuild = g_eyeTasks[g].ltRender = nullptr;
    mvrpass::SetLiveTrackVtables(ltRender, ltBuild);
    // O3: the outer groups' CForwardRender (draws focus's transparent objects as view 1).
    uintptr_t fwdRender = 0, blurRender = 0;
    for (size_t i = 0; i < p->n && !(fwdRender && blurRender); ++i) {
        if (p->entries[i].group > OuterR) continue;
        if (!fwdRender && !strcmp(p->entries[i].name, "CForwardRender")) hooks::TryRead(items[i].task, &fwdRender, 8);
        if (!blurRender && p->entries[i].blurRender) hooks::TryRead(items[i].task, &blurRender, 8);
    }
    mvrpass::SetForwardRenderVtable(fwdRender);
    mvrpass::SetPostForwardVtable(blurRender);
    std::vector<uint32_t> idx(p->n);
    for (uint32_t i = 0; i < p->n; ++i) idx[i] = i;
    std::sort(idx.begin(), idx.end(), [&](uint32_t a, uint32_t b) { return items[a].task < items[b].task; });
    for (uint32_t i : idx) {
        p->tasks.push_back((uintptr_t)items[i].task);
        p->entry.push_back(i);
    }
    Log("Quad: task profile: %zu leaf tasks (outer L %zu, outer R %zu, focus L %zu, focus R %zu)%s", p->n, count[OuterL],
        count[OuterR], count[FocusL], count[FocusR], g_profOn ? "" : "; off ([debug] task_profile=0)");
    PublishProfile(p);
}

// One line per eye group: per frame and task in build order its Execute time, "+" the render thread's gap before it
// (from the end of the task it ran before; for CBeginEye that is the gap between groups) and "w" the share of its runs on
// other threads; then the sums against the group's CPU (CBeginEye to CEndEye). Counters are reset.
void LogProfileLocked(const Stats& s) {
    const Profile* p = g_profile.load(std::memory_order_acquire);
    if (!p) return;
    if (!g_qpcFreq) return;
    const double freq = (double)g_qpcFreq;
    std::vector<uint32_t> order(p->n);
    for (uint32_t i = 0; i < p->n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        const ProfTask &x = p->entries[a], &y = p->entries[b];
        return x.group != y.group ? x.group < y.group : x.order < y.order;
    });
    std::vector<uint64_t> ticks(p->n), calls(p->n), gaps(p->n), off(p->n);
    for (uint32_t i = 0; i < p->n; ++i) {
        ticks[i] = p->entries[i].ticks.exchange(0, std::memory_order_relaxed);
        calls[i] = p->entries[i].calls.exchange(0, std::memory_order_relaxed);
        gaps[i] = p->entries[i].gapTicks.exchange(0, std::memory_order_relaxed);
        off[i] = p->entries[i].offThread.exchange(0, std::memory_order_relaxed);
    }
    struct UnlistedTime {
        const char* name;
        double own, gap, calls;
    };
    std::vector<UnlistedTime> unlisted[kGroups];
    for (int g = 0; g < kGroups; ++g)
        for (UnlistedTask& u : g_unlisted[g]) {
            if (!u.vt.load(std::memory_order_acquire)) break;
            const double own = (double)u.own.exchange(0, std::memory_order_relaxed), gap = (double)u.gap.exchange(0, std::memory_order_relaxed);
            unlisted[g].push_back({u.name, own * 1000.0 / freq, gap * 1000.0 / freq, (double)u.calls.exchange(0, std::memory_order_relaxed)});
        }
    if (!g_profOn) return;
    for (int g = 0; g < kGroups; ++g) {
        uint64_t frames = 0;
        for (uint32_t i = 0; i < p->n; ++i)
            if (p->entries[i].group == g && p->entries[i].begin) frames = calls[i];
        if (!frames) continue;
        std::string line;
        double sum = 0, gapSum = 0, offSum = 0;
        for (uint32_t i : order) {
            const ProfTask& e = p->entries[i];
            if (e.group != g || !calls[i]) continue;
            const double ms = ticks[i] * 1000.0 / freq / frames;
            const double gap = gaps[i] * 1000.0 / freq / frames;
            sum += ms;
            if (!e.begin) gapSum += gap;
            if (off[i]) offSum += ms;
            if (ms < 0.0005 && gap < 0.0005) continue;  // keeps the line short (outer L has about 70 tasks)
            char item[128];
            int k = snprintf(item, sizeof(item), "%s %.3f", e.name, ms);
            if (gap >= 0.0005) k += snprintf(item + k, sizeof(item) - k, "+%.3f", gap);
            if (calls[i] != frames) k += snprintf(item + k, sizeof(item) - k, " x%.2f", calls[i] / (double)frames);
            if (off[i]) snprintf(item + k, sizeof(item) - k, " w%.0f%%", 100.0 * off[i] / calls[i]);
            if (!line.empty()) line += ", ";
            line += item;
        }
        const double group = s.full ? s.cpuMs[g] / s.full : 0;
        Log("Quad task CPU per frame (%s, %llu frames; group %.3f ms = tasks %.3f + rest %.3f; gaps inside %.3f, tasks on "
            "other threads %.3f): %s", kGroupNames[g], (unsigned long long)frames, group, sum, group - sum, gapSum,
            offSum, line.c_str());
        std::sort(unlisted[g].begin(), unlisted[g].end(),
                  [](const UnlistedTime& a, const UnlistedTime& b) { return a.own + a.gap > b.own + b.gap; });
        std::string more;
        double all = 0;
        for (const UnlistedTime& u : unlisted[g]) {
            all += (u.own + u.gap) / frames;
            if ((u.own + u.gap) / frames < 0.0005) continue;
            char item[128];
            snprintf(item, sizeof(item), "%s%s %.3f+%.3f x%.2f", more.empty() ? "" : ", ", u.name, u.own / frames, u.gap / frames, u.calls / frames);
            more += item;
        }
        if (!more.empty())
            Log("Quad task CPU per frame (%s), tasks not listed above and the ends of task groups %.3f ms: %s", kGroupNames[g], all, more.c_str());
    }
}

// After a builder call: every task the builder added to a focus group, and to the groups inside it (from the recorded
// "add task" calls). The group of each eye group is the one its CBeginEye was added to; the four must differ, each
// focus set must hold its CBeginEye and CEndEye and no outer task, else nothing is skipped (outer only off for this graph).
void BuildSkipSetLocked() {
    ClearGroups();
    if (!g_execPatched || !g_graph.ok) return;
    void* grp[kGroups] = {};
    for (const AddCall& a : g_adds)
        for (int g = 0; g < kGroups; ++g)
            if (!grp[g] && a.task == g_graph.begin[g]) grp[g] = a.group;
    // Diagnostics: the build-time group and +0x848 of CBeginEye/CEndEye after the builder.
    char now[kGroups][64] = {};
    for (int g = 0; g < kGroups; ++g) {
        void* b = nullptr;
        void* e = nullptr;
        hooks::TryRead((uint8_t*)g_graph.begin[g] + kTaskGroup, &b, 8);
        hooks::TryRead((uint8_t*)g_graph.end[g] + kTaskGroup, &e, 8);
        snprintf(now[g], sizeof(now[g]), "%p/%p", b, e);
    }
    char why[192] = "";
    for (int g = 0; g < kGroups && !why[0]; ++g) {
        if (!grp[g]) snprintf(why, sizeof(why), "%s: CBeginEye not added to a group in the builder", kGroupNames[g]);
        for (int k = 0; k < g && !why[0]; ++k)
            if (grp[k] == grp[g])
                snprintf(why, sizeof(why), "%s and %s share group %p", kGroupNames[k], kGroupNames[g], grp[g]);
    }
    std::unordered_set<void*> member[2];
    for (int f = 0; f < 2 && !why[0]; ++f) {
        std::unordered_set<void*>& m = member[f];
        m.insert(grp[FocusL + f]);
        // Closure over nested groups; a group may get its tasks before or after it is added itself.
        for (bool grew = true; grew;) {
            grew = false;
            for (const AddCall& a : g_adds)
                if (m.count(a.group) && m.insert(a.task).second) grew = true;
        }
        if (!m.count(g_graph.begin[FocusL + f]) || !m.count(g_graph.end[FocusL + f]))
            snprintf(why, sizeof(why), "%s set of %zu tasks misses its CBeginEye or CEndEye", kGroupNames[FocusL + f],
                     m.size());
    }
    for (int f = 0; f < 2 && !why[0]; ++f)
        for (int g = OuterL; g <= OuterR; ++g)
            if (member[f].count(g_graph.begin[g]) || member[f].count(g_graph.end[g]) || member[f].count(grp[g]))
                snprintf(why, sizeof(why), "%s set holds tasks of %s", kGroupNames[FocusL + f], kGroupNames[g]);
    if (!why[0])
        for (void* t : member[0])
            if (member[1].count(t)) {
                snprintf(why, sizeof(why), "focus L and focus R sets share task %p", t);
                break;
            }
    Log("Quad: builder recorded %zu add-task calls; eye task groups (build time) outer L %p, outer R %p, focus L %p, "
        "focus R %p; +0x848 of CBeginEye/CEndEye now: %s, %s, %s, %s",
        g_adds.size(), grp[0], grp[1], grp[2], grp[3], now[0], now[1], now[2], now[3]);
    if (why[0]) {
        Log("Quad: focus tasks not recognized (%s); quad <-> outer only off for this graph", why);
        hooks::CheckFailed("task graph", why);
        return;
    }
    // Only tasks added to nothing but the focus sets are skipped: a task (or the focus group itself) that was also
    // added to a group outside them keeps running.
    std::unordered_set<void*> shared;
    for (const AddCall& a : g_adds) {
        const bool in = member[0].count(a.task) || member[1].count(a.task);
        if (in && !member[0].count(a.group) && !member[1].count(a.group)) shared.insert(a.task);
    }
    for (int f = 0; f < 2 && !why[0]; ++f)
        if (shared.count(g_graph.begin[FocusL + f]) || shared.count(g_graph.end[FocusL + f]))
            snprintf(why, sizeof(why), "%s CBeginEye or CEndEye is also in another group", kGroupNames[FocusL + f]);
    if (why[0]) {
        Log("Quad: focus tasks not recognized (%s); quad <-> outer only off for this graph", why);
        hooks::CheckFailed("task graph", why);
        return;
    }
    // Only leaf tasks are skipped. A group's Execute runs its children's scheduler and the executor waits for its
    // result (+0xf50), so a skipped group never finishes and the frame hangs (second M4.5 run). Leaves are the tasks
    // whose vtable +0x28 is the shared "return false" (the executor's second path).
    auto* s = new SkipSet;
    size_t groups = 0;
    for (const auto& m : member)
        for (void* t : m) {
            if (shared.count(t)) continue;
            uintptr_t vt = 0, slot = 0, finish = 0;
            if (!hooks::TryRead(t, &vt, 8) || !hooks::TryRead((void*)(vt + kIsGroupSlot * 8), &slot, 8) ||
                !hooks::TryRead((void*)(vt + kFinishSlot * 8), &finish, 8) || slot != hooks::Address(Id::LeafIsGroup) ||
                finish != hooks::Address(Id::TaskFinish)) {
                ++groups;
                continue;
            }
            s->tasks.push_back((uintptr_t)t);
        }
    std::sort(s->tasks.begin(), s->tasks.end());
    for (int f = 0; f < 2 && !why[0]; ++f)
        if (!std::binary_search(s->tasks.begin(), s->tasks.end(), (uintptr_t)g_graph.begin[FocusL + f]))
            snprintf(why, sizeof(why), "%s CBeginEye is not a leaf task", kGroupNames[FocusL + f]);
    if (why[0]) {
        delete s;
        Log("Quad: focus tasks not recognized (%s); quad <-> outer only off for this graph", why);
        hooks::CheckFailed("task graph", why);
        return;
    }
    Log("Quad: outer-only mode skips %zu leaf tasks (Execute replaced by Finish; focus L %zu, focus R %zu tasks; %zu also in "
        "other groups and %zu groups or other tasks keep running)",
        s->tasks.size(), member[0].size(), member[1].size(), shared.size(), groups);
    PublishSkipSet(s);
}

// The recorded graph is still alive: the focus groups' CBeginEye and CEndEye keep their vtables.
bool GroupsAliveLocked() {
    for (int f = 0; f < 2; ++f) {
        uintptr_t vt[2] = {};
        if (!hooks::TryRead(g_graph.begin[FocusL + f], &vt[0], 8) || !hooks::TryRead(g_graph.end[FocusL + f], &vt[1], 8) ||
            vt[0] != hooks::Address(Id::VtBeginEye) || vt[1] != hooks::Address(Id::VtEndEye))
            return false;
    }
    return true;
}

void FreeRetiredSets() {
    for (const SkipSet* s : g_retired) delete s;
    g_retired.clear();
    for (const Profile* p : g_profRetired) delete p;
    g_profRetired.clear();
}

// Stall watch (its own thread, never touches the render thread's state): when no frame starts for 3 s while outer only
// is on, the log gets the last task run and the last one skipped, with their vtables, once per stall.
std::atomic<double> g_frameStartMs{0};

std::string TaskName(uint8_t* t) {
    char buf[96];
    uintptr_t vt = 0;
    if (!t || !hooks::TryRead(t, &vt, 8))
        snprintf(buf, sizeof(buf), "%p", (void*)t);
    else
        snprintf(buf, sizeof(buf), "%p (vtable AMS2AVX.exe+0x%llX)", (void*)t, (unsigned long long)(vt - hooks::ExeBase()));
    return buf;
}

void StartStallWatch() {
    std::thread([] {
        bool logged = false;
        for (;;) {
            Sleep(500);
            const double since = NowMs() - g_frameStartMs.load();
            if (!g_skip.load() || g_frameStartMs.load() == 0 || since < 3000) {
                logged = false;
                continue;
            }
            if (logged) continue;
            logged = true;
            Guarded("stall watch", [&] {
                Log("Quad: STALL: no frame for %.1f s in outer-only mode; last task run %s, last skipped %s, %llu skipped so far",
                    since / 1000.0, TaskName(g_lastRun.load()).c_str(), TaskName(g_lastSkipped.load()).c_str(),
                    (unsigned long long)g_skipped.load());
            });
        }
    }).detach();
}

// ---------------------------------------------------------------- view 2 swap

// The engine's VR device (app+0xe0), or null outside VR. The app type check is the one the engine does before it.
uint8_t* VrDevice() {
    if (!g_app) return nullptr;
    int type = *(int*)(g_app + g_appType);
    if (type != 5 && (unsigned)(type - 7) >= 3) return nullptr;
    return *(uint8_t**)(g_app + g_appVr);
}

bool NearTan(float a, float b) { return std::fabs(a - b) <= 2e-3f; }

// Focus eye data from the source eye's: the same block with the focus window's tangents and projection. The engine
// builds the matrix from the tangents the game got from GetProjectionMatrix (full FOV in quad mode), so both must match
// the geometry; otherwise false (and the reason in `why`).
bool FocusEyeData(const uint8_t* src, const focus::Eye& e, uint8_t* out, char* why, size_t whySize) {
    memcpy(out, src, g_vrEyeSize);
    const float* tan = (const float*)(src + kEyeTangents);
    const float* m = (const float*)(src + kEyeProj);  // m[i * 4 + j]: row i, column j
    if (!NearTan(tan[0], e.b) || !NearTan(tan[1], -e.t) || !NearTan(tan[2], -e.l) || !NearTan(tan[3], e.r)) {
        snprintf(why, whySize, "engine tangents {%.5f %.5f %.5f %.5f}, expected {b -t -l r} = {%.5f %.5f %.5f %.5f}",
                 tan[0], tan[1], tan[2], tan[3], e.b, -e.t, -e.l, e.r);
        return false;
    }
    // Clip space of the focus window: x' = sx * x + ox * w, y' = sy * y + oy * w (NDC x = m00 * x/z + m20 for the
    // engine's z forward, the same function of the view tangent as in OpenVR). Row vectors, so the x and y columns
    // of the matrix change.
    const double sx = (e.r - e.l) / (double)(e.fr - e.fl), ox = ((e.r + e.l) - (e.fr + e.fl)) / (double)(e.fr - e.fl);
    const double sy = (e.b - e.t) / (double)(e.fb - e.ft), oy = ((e.b + e.t) - (e.fb + e.ft)) / (double)(e.fb - e.ft);
    float* fm = (float*)(out + kEyeProj);
    for (int i = 0; i < 4; ++i) {
        fm[i * 4 + 0] = (float)(sx * m[i * 4 + 0] + ox * m[i * 4 + 3]);
        fm[i * 4 + 1] = (float)(sy * m[i * 4 + 1] + oy * m[i * 4 + 3]);
    }
    float* ft = (float*)(out + kEyeTangents);
    ft[0] = e.fb;
    ft[1] = -e.ft;
    ft[2] = -e.fl;
    ft[3] = e.fr;
    // The engine's own tangent formula (0xd6bf30) on the new matrix must give the focus window back.
    float chk[4] = {(1 - fm[9]) / fm[5], (1 + fm[9]) / fm[5], (1 + fm[8]) / fm[0], (1 - fm[8]) / fm[0]};
    for (int k = 0; k < 4; ++k) {
        if (!NearTan(chk[k], ft[k])) {
            snprintf(why, whySize, "focus matrix gives tangents {%.5f %.5f %.5f %.5f}, expected {%.5f %.5f %.5f %.5f}",
                     chk[0], chk[1], chk[2], chk[3], ft[0], ft[1], ft[2], ft[3]);
            return false;
        }
    }
    return true;
}

// The camera of the view 2 slot gets the focus projection; it must be an engine camera that holds exactly the
// source eye's matrix (the camera functor sets it every frame) and no pending rebuild from FOV.
bool CameraReady(const uint8_t* cam, const uint8_t* srcEye, char* why, size_t whySize) {
    static const bool forced = hooks::ForcedCheck("camera_check");
    if (forced) {
        snprintf(why, whySize, "camera check failed on purpose ([debug] resolve_fail=camera_check)");
        return false;
    }
    if (!cam) {
        snprintf(why, whySize, "no camera in the view 2 slot");
        return false;
    }
    uintptr_t vt = *(const uintptr_t*)cam;
    if (!hooks::Matches(Id::CamVtable, vt)) {
        snprintf(why, whySize, "camera %p has vtable AMS2AVX.exe+0x%llX, not the camera class", (const void*)cam,
                 (unsigned long long)(vt - hooks::ExeBase()));
        return false;
    }
    if (cam[kCamProjDirty]) {
        snprintf(why, whySize, "camera %p rebuilds its projection from FOV (flag +0x402 set)", (const void*)cam);
        return false;
    }
    if (memcmp(cam + kCamProj, srcEye + kEyeProj, kMatSize) != 0) {
        const float* a = (const float*)(cam + kCamProj);
        const float* b = (const float*)(srcEye + kEyeProj);
        snprintf(why, whySize, "camera %p projection [%.5f %.5f %.5f %.5f] is not the eye's [%.5f %.5f %.5f %.5f]",
                 (const void*)cam, a[0], a[5], a[8], a[9], b[0], b[5], b[8], b[9]);
        return false;
    }
    return true;
}

void LogFocusFirst(int group, const uint8_t* src, const uint8_t* foc, const uint8_t* cam) {
    const float* t0 = (const float*)(src + kEyeTangents);
    const float* t1 = (const float*)(foc + kEyeTangents);
    const float* m0 = (const float*)(src + kEyeProj);
    const float* m1 = (const float*)(foc + kEyeProj);
    Log("Quad: %s projection: eye tangents {b -t -l r} {%.5f %.5f %.5f %.5f} -> {%.5f %.5f %.5f %.5f}; matrix m00 m11 "
        "m20 m21 [%.5f %.5f %.5f %.5f] -> [%.5f %.5f %.5f %.5f]; camera %p",
        kGroupNames[group], t0[0], t0[1], t0[2], t0[3], t1[0], t1[1], t1[2], t1[3], m0[0], m0[5], m0[8], m0[9], m1[0],
        m1[5], m1[8], m1[9], (const void*)cam);
}

// This frame's focus window of eye i: the one SetGaze placed, or the session's fixed one (SetupLocked) when SetGaze
// did not run for this frame.
const focus::Eye& WindowEyeLocked(int i) {
    return g_window.frame && g_window.frame == g_frameNo ? g_window.eye[i] : g_focus.geo.eye[i];
}

// The window the focus projection is made from. Test switch focus_break spoils it while the composition still places
// the focus image at the window's grid position (x0, y0), so the image check must see a mismatch: 1 moved right by 10%
// of the window width, 2 enlarged 1.25x around its center, 3 moved right by 3%.
focus::Eye ProjectionWindowLocked(int i) {
    focus::Eye e = WindowEyeLocked(i);
    const float w = e.fr - e.fl, h = e.fb - e.ft;
    switch (g_focusBreak) {
        case 1:
        case 3: {
            const float dx = (g_focusBreak == 1 ? 0.10f : 0.03f) * w;
            e.fl += dx;
            e.fr += dx;
            break;
        }
        case 2: {
            const float cx = (e.fl + e.fr) * 0.5f, cy = (e.ft + e.fb) * 0.5f;
            e.fl = cx - 0.625f * w;
            e.fr = cx + 0.625f * w;
            e.ft = cy - 0.625f * h;
            e.fb = cy + 0.625f * h;
            break;
        }
        default:
            break;
    }
    return e;
}

// Window center tangents of eye i (0 = left) as in the mbucchia layer: the gaze (NDC of the full projection, null =
// none) plus the focus offsets, or straight ahead (plus the pre-M7 center_x/center_y tangents) plus the fixed offsets.
// Offsets are NDC; the horizontal one is negated for the left eye, so + moves both windows away from the nose.
void WindowCenter(const focus::Eye& e, int i, const float* ndc, float& cx, float& cy) {
    const Config& c = Cfg();
    const float mirror = i ? 1.0f : -1.0f;
    if (ndc) {
        focus::NdcToTangent(e, ndc[0] + mirror * c.focusOffsetX, ndc[1] + c.focusOffsetY, cx, cy);
        return;
    }
    cx = c.quadCenterX + mirror * c.fixedOffsetX * 0.5f * (e.r - e.l);
    cy = c.quadCenterY + c.fixedOffsetY * 0.5f * (e.b - e.t);
}

// Grid pixels from the window edge to where the focus shows pixel for pixel (the larger axis with the mbucchia curve),
// left out of the focus vs composed shot comparison.
float SharpInsetLocked() {
    const Config& c = Cfg();
    if (c.legacyEdge) return (float)(c.quadMarginPx + c.quadFeatherPx);
    const float shown = (float)std::max(g_focus.geo.focusW, g_focus.geo.focusH) - 2.0f * c.quadMarginPx;
    return c.quadMarginPx + c.smoothen * std::max(0.0f, shown);
}

void CullMissLocked(int group, const char* why) {
    if (!g_cull.missLogged) {
        g_cull.missLogged = true;
        Log("Quad: %s without focus culling in frame %llu (%s); off after %d misses in a row", kGroupNames[group],
            (unsigned long long)g_frameNo, why, kCullMissLimit);
    }
    if (++g_cull.misses >= kCullMissLimit) {
        g_cull.failed = true;
        Log("Quad: focus culling OFF until the next builder call (%s: %s); the focus groups draw the eye's set",
            kGroupNames[group], why);
    }
}

// Focus culling (M9.3), after the focus projection is in: the engine's gather and processor run again for a frustum
// block with the focus window's side planes, and the draw queue the group reads gets their result. The block layout is
// learned from the source eye's engine block every time, so a block that does not match the expected format is never
// written. Near and far, the camera (distances and LOD) and the include and exclude flags stay the eye's.
void CullLocked(uint8_t* ctx, int group, const uint8_t* cam, const uint8_t* srcEye, const uint8_t* focusEye, Run& run) {
    if (!g_cullOn || g_cull.failed || g_cullFault || !focus_cull::Available()) return;
    // O3: the group's queue goes empty before its forward recording (EmptyQueueLocked), so a culled one is not needed
    if (!mvrpass::TransparentFromOuterWhy(group - FocusL)) {
        mvrpass::TransparentFocus(group - FocusL, false, true);
        return;
    }
    char why[256] = "";
    if (cam[kCamRotDirty] || cam[kCamPosDirty]) {
        CullMissLocked(group, "camera view matrix not up to date (flags +0x400/+0x401)");
        return;
    }
    const float* view = (const float*)(cam + kCamView);
    const uint8_t* eyeBlock = ctx + kCtxCamBlock + kFocusView * kCamBlockSize;  // the source view's after the swap
    focus_cull::Layout lay;
    if (!g_cullGeomLogged) {
        g_cullGeomLogged = true;
        Log("Quad: focus culling geometry (%s, frame %llu): %s", kGroupNames[group], (unsigned long long)g_frameNo,
            focus_cull::Describe(eyeBlock, view, (const float*)(srcEye + kEyeProj)).c_str());
    }
    if (!focus_cull::Learn(eyeBlock, view, (const float*)(srcEye + kEyeProj), lay, why, sizeof(why))) {
        CullMissLocked(group, why);
        return;
    }
    uint8_t* blk = g_cullBlock[group - FocusL];
    focus_cull::Build(eyeBlock, lay, view, (const float*)(focusEye + kEyeProj), kCullMargin, blk);
    focus_cull::Result res;
    bool fault = false;
    if (!focus_cull::Run(ctx, blk, res, fault, why, sizeof(why))) {
        if (res.notYet) return;
        if (fault) {
            g_cullFault = true;
            Log("Quad: ERROR: focus culling stopped for this session (%s, frame %llu): %s", kGroupNames[group],
                (unsigned long long)g_frameNo, why);
        } else {
            CullMissLocked(group, why);
        }
        return;
    }
    g_cull.misses = 0;
    run.culled = true;
    run.cull = res;
    if (!g_cull.logged) {
        g_cull.logged = true;
        Log("Quad: %s culled for the focus window (frame %llu, %.3f ms): renderables %u -> %u, draw queue %u -> %u; "
            "block planes left/right/bottom/top %d %d %d %d, masks 0x%08X/0x%08X, margin %.2f NDC",
            kGroupNames[group], (unsigned long long)g_frameNo, res.ms, res.setEye, res.setFocus, res.queueEye,
            res.queueFocus, lay.side[0], lay.side[1], lay.side[2], lay.side[3], lay.maskSet, lay.maskClear, kCullMargin);
    }
}

// Before a focus group: view 2 takes the source view's camera slot, frustum block and lighting environment (focus L),
// and the camera and the VR device eye data of view 2 get the focus window of the group's eye. The deferred lighting
// reads the eye tangents straight from the VR device by view - 1 (0x9ce0e8), the passes read the projection from the
// camera (+0x138, +0x150). The frustum block stays the eye's (built from FOV, a superset of the focus window); focus
// culling gives the group a draw queue culled for its window.
// `early`: the MVR early run inside outer's group (B9a, B9d) renders no image of its own, so focus R needs no outer R
// copy yet (it is made at outer R's CEndEye, after the run); focus R's own group checks it as always.
void SwapInLocked(uint8_t* ctx, int group, int src, Run& run, bool cull = true, bool early = false) {
    Swap& s = g_swap;
    memcpy(s.slot, ctx + g_ctxSlots + kFocusView * kSlotSize, kSlotSize);
    memcpy(s.block, ctx + kCtxCamBlock + kFocusView * kCamBlockSize, kCamBlockSize);
    memcpy(&s.query, ctx + kCtxQuery + kFocusView * 4, 4);
    // s.ctx, s.vr and s.cam are set once their originals are saved, so a fault halfway leaves RestoreLocked correct.
    s.ctx = ctx;
    s.group = group;
    s.vr = nullptr;
    s.cam = nullptr;
    if (src != kFocusView) {
        memcpy(ctx + g_ctxSlots + kFocusView * kSlotSize, ctx + g_ctxSlots + src * kSlotSize, kSlotSize);
        memcpy(ctx + kCtxCamBlock + kFocusView * kCamBlockSize, ctx + kCtxCamBlock + src * kCamBlockSize,
               kCamBlockSize);
        memcpy(ctx + kCtxQuery + kFocusView * 4, ctx + kCtxQuery + src * 4, 4);
        run.swapped = true;
    }
    uint8_t* vr = VrDevice();
    if (!vr) return;
    uint8_t* eye = vr + g_vrEyeData + (kFocusView - 1) * g_vrEyeSize;
    const uint8_t* srcEye = vr + g_vrEyeData + (src - 1) * g_vrEyeSize;
    memcpy(s.eye, eye, g_vrEyeSize);
    s.vr = vr;
    uint8_t data[kVrEyeMax];
    bool proj = false;
    // Focus R ends in the right Submit texture, which then is the right eye's only image: without this frame's outer
    // R copy it must stay the plain eye view, not the focus window.
    const Copy& outerR = g_copy[CopyOuterR];
    if (g_focus.on && !g_focus.projFailed && group == FocusR && !early && (!outerR.frame || !outerR.tex)) {
        if (!g_focus.noCopyLogged) {
            g_focus.noCopyLogged = true;
            Log("Quad: focus R without the focus projection in frame %llu: no outer R copy (the right eye gets the "
                "plain eye view at the focus size)", (unsigned long long)g_frameNo);
        }
    } else if (g_focus.on && !g_focus.projFailed) {
        char why[256] = "";
        uint8_t* cam = *(uint8_t**)(ctx + g_ctxSlots + kFocusView * kSlotSize);
        const focus::Eye win = ProjectionWindowLocked(src - 1);
        proj = CameraReady(cam, srcEye, why, sizeof(why)) && FocusEyeData(srcEye, win, data, why, sizeof(why));
        run.x0 = win.x0;
        run.y0 = win.y0;
        run.win = win;
        if (!proj) {
            if (!g_focus.missLogged) {
                g_focus.missLogged = true;
                Log("Quad: %s without the focus projection in frame %llu (%s); off after %d misses in a row",
                    kGroupNames[group], (unsigned long long)g_frameNo, why, kProjMissLimit);
            }
            if (++g_focus.projMisses >= kProjMissLimit) {
                g_focus.projFailed = true;
                Log("Quad: focus projection OFF until the next builder call (%s: %s); %s", kGroupNames[group], why,
                    g_execPatched ? "watchdog: outer only" : "the focus groups render the eye views");
                hooks::CheckFailed("focus projection", why);
                if (g_execPatched)
                    snprintf(g_autoOuter, sizeof(g_autoOuter), "focus projection check failed (%s)",
                             kGroupNames[group]);
            }
        } else {
            g_focus.projMisses = 0;
            if (!g_focus.logged[group]) {
                g_focus.logged[group] = true;
                LogFocusFirst(group, srcEye, data, cam);
            }
            memcpy(s.camProj, cam + kCamProj, kMatSize);
            s.cam = cam;
            memcpy(cam + kCamProj, data + kEyeProj, kMatSize);
            if (cull) CullLocked(ctx, group, cam, srcEye, data, run);
        }
    }
    if (!proj) memcpy(data, srcEye, g_vrEyeSize);
    if (proj || src != kFocusView) {
        memcpy(eye, data, g_vrEyeSize);
        run.eyeSwapped = true;
    }
    run.projected = proj;
}

// MVR gate B8: this frame's focus window of eye i as the map from outer's clip space that FocusEyeData puts into the
// focus projection.
void MvrWindowLocked(int i) {
    if (!mvrpass::On()) return;
    if (const uint8_t* vr = VrDevice()) mvrpass::SetNearPlane(-((const float*)(vr + g_vrEyeData + i * g_vrEyeSize + kEyeProj))[14]);
    const bool valid = g_focus.on && !g_focus.projFailed;
    const focus::Eye e = ProjectionWindowLocked(i);
    if (!valid || e.fr == e.fl || e.fb == e.ft) {
        mvrpass::SetWindow(i, false, 1, 0, 1, 0, 0, 0);
        return;
    }
    const double sx = (e.r - e.l) / (double)(e.fr - e.fl), ox = ((e.r + e.l) - (e.fr + e.fl)) / (double)(e.fr - e.fl);
    const double sy = (e.b - e.t) / (double)(e.fb - e.ft), oy = ((e.b + e.t) - (e.fb + e.ft)) / (double)(e.fb - e.ft);
    mvrpass::SetWindow(i, true, sx, ox, sy, oy, g_focus.gameW, g_focus.gameH);
}

// The four views (mvr_pass.h SetFourViews), at outer L's CBeginEye: the engine's cameras and projections of both eyes in
// this frame, and focus R's window, which outer L's passes need too.
void FourEyesLocked(const uint8_t* beginTask) {
    if (!mvrpass::FourViewsWanted()) return;
    MvrWindowLocked(1);
    fourviews::Eyes e;
    const uint8_t* vr = VrDevice();
    const uint8_t* ctx = *(uint8_t* const*)(beginTask + g_taskCtx);
    e.why = !vr ? "no VR device of the engine" : !ctx ? "no render context" : nullptr;
    for (int i = 0; i < 2 && !e.why; ++i) {
        const uint8_t* cam = *(uint8_t* const*)(ctx + g_ctxSlots + (i + 1) * kSlotSize);
        const uint8_t* eye = vr + g_vrEyeData + i * g_vrEyeSize;
        if (!cam || !hooks::Matches(Id::CamVtable, *(const uintptr_t*)cam))
            e.why = "an eye without an engine camera";
        else if (cam[kCamRotDirty] || cam[kCamPosDirty])
            e.why = "an eye's camera not up to date";
        else if (cam[kCamProjDirty] || memcmp(cam + kCamProj, eye + kEyeProj, kMatSize) != 0)
            e.why = "an eye's camera without the eye's projection";
        else {
            memcpy(e.view[i], cam + kCamView, kMatSize);
            memcpy(e.proj[i], eye + kEyeProj, kMatSize);
        }
    }
    e.valid = !e.why;
    fourviews::SetEyes(e);
}

void RestoreLocked() {
    Swap& s = g_swap;
    if (!s.ctx) return;
    uint8_t* ctx = s.ctx;
    s.ctx = nullptr;
    s.group = -1;
    if (s.cam) memcpy(s.cam + kCamProj, s.camProj, kMatSize);
    s.cam = nullptr;
    memcpy(ctx + g_ctxSlots + kFocusView * kSlotSize, s.slot, kSlotSize);
    memcpy(ctx + kCtxCamBlock + kFocusView * kCamBlockSize, s.block, kCamBlockSize);
    memcpy(ctx + kCtxQuery + kFocusView * 4, &s.query, 4);
    if (s.vr) memcpy(s.vr + g_vrEyeData + (kFocusView - 1) * g_vrEyeSize, s.eye, g_vrEyeSize);
    s.vr = nullptr;
}

// ---------------------------------------------------------------- frame bookkeeping

void FinishFrameLocked() {
    if (!g_began && !g_ended) return;  // no eye group of the VR graph ran (menu, loading)
    ++g_st.frames;
    // Outer-only mode: only the outer groups run.
    const unsigned want = g_frameSkip ? 0x3u : 0xFu;
    if (g_frameSkip) {
        ++g_st.outerFrames;
        if (g_began & ~want) {
            ++g_st.skipLeaks;
            if (!g_skipLeakLogged) {
                g_skipLeakLogged = true;
                Log("Quad: WARNING: a focus group ran in outer-only mode in frame %llu (began 0x%X): some tasks reach Execute "
                    "outside the patched executor", (unsigned long long)g_frameNo, g_began);
            }
        }
    }
    bool full = (g_began & want) == want && (g_ended & want) == want;
    if (!full) {
        ++g_st.partial;
        // In the race every frame runs all eye groups; a partial frame means the graph is gone and other tasks
        // reuse the recorded addresses. Off until the next builder call.
        if (g_graph.ok) {
            g_graph = Graph{};
            ClearGroups();
            Log("Quad: frame %llu ran only part of the eye groups (began 0x%X, ended 0x%X): race graph gone, focus "
                "groups off until the next builder call", (unsigned long long)g_frameNo, g_began, g_ended);
        }
    } else {
        ++g_st.full;
        for (int g = 0; g < kGroups; ++g)
            if (want & (1u << g)) g_st.cpuMs[g] += g_run[g].t1 - g_run[g].t0;
    }
    if (g_run[FocusL].swapped) ++g_st.swaps;
    if (g_run[FocusL].eyeSwapped) ++g_st.eyeSwaps;
    if (g_run[FocusL].projected && g_run[FocusR].projected) {
        ++g_st.projected;
        if (g_cullOn && !g_cullFault) ++g_st.cullOnFrames;
    }
    if (full && g_run[FocusL].culled && g_run[FocusR].culled) {
        ++g_st.cullFrames;
        g_st.setEye += g_run[FocusL].cull.setEye;
        g_st.queueEye += g_run[FocusL].cull.queueEye;
        for (int i = 0; i < 2; ++i) {
            const focus_cull::Result& c = g_run[FocusL + i].cull;
            g_st.cullMs[i] += c.ms;
            g_st.setFocus[i] += c.setFocus;
            g_st.queueFocus[i] += c.queueFocus;
        }
    }
    // Expected: outer L writes into the left Submit texture, the other groups into the right one. Only frames
    // after the first Submit count (track loading runs the eye groups without Submit and without the D3D11 hook).
    // With clones (M7.3, M7.4) a group writes the clone of its Submit texture.
    bool submitting = g_lastSubmit[0] && g_lastSubmit[1];
    bool outOk = g_run[OuterL].out && clones::Original(g_run[OuterL].out) == g_lastSubmit[0];
    for (int g = OuterR; g < kGroups; ++g)
        if (want & (1u << g)) outOk &= g_run[g].out && clones::Original(g_run[g].out) == g_lastSubmit[1];
    if (full && submitting && !outOk) ++g_st.outNotSubmit;
    if (full && submitting && g_detailLeft > 0) {
        --g_detailLeft;
        Log("Quad frame %llu (all four eye groups%s):", (unsigned long long)g_frameNo,
            outOk ? ", outputs are the Submit textures as expected" : ", OUTPUTS DIFFER from the Submit textures");
        for (int g = 0; g < kGroups; ++g) {
            const Run& r = g_run[g];
            char line[256];
            const char* what = "";
            if (g >= FocusL) {
                if (r.projected)
                    what = r.swapped ? "  (view 1 fields, focus projection in the camera and the VR eye data)"
                                     : "  (focus projection in the camera and the VR eye data)";
                else if (r.swapped)
                    what = r.eyeSwapped ? "  (view 1 fields and VR eye data, NO focus projection)"
                                        : "  (view 1 fields, VR eye data NOT swapped, NO focus projection)";
                else
                    what = "  (NO focus projection)";
            }
            snprintf(line, sizeof(line), "  %-8s CBeginEye +%7.3f ms  CEndEye +%7.3f ms (%.3f ms)  output %p%s",
                     kGroupNames[g], r.t0 - g_frameT0, r.t1 - g_frameT0, r.t1 - r.t0, r.out, what);
            LogRaw(line);
        }
    }
    g_began = g_ended = 0;
    for (Run& r : g_run) r = Run{};
    for (Copy& c : g_copy) c.frame = false;
}

bool Pressed(int mod, int key, bool& wasDown) {
    bool down = key && (GetAsyncKeyState(key) & 0x8000) && (!mod || (GetAsyncKeyState(mod) & 0x8000));
    bool pressed = down && !wasDown;
    wasDown = down;
    return pressed;
}

void TestSwitchesLocked();  // below, with the switches

// Debug hotkeys and the outer-only decision for the frame that starts now.
void HandleToolsLocked() {
    const Config& c = Cfg();
    if (c.overlay != g_overlayCfg) {  // the ini changed (live reload)
        g_overlayCfg = c.overlay;
        g_overlay = c.overlay;
        Log("Quad: debug overlay %s (ini)", g_overlay ? "on" : "off");
    }
    if (Pressed(c.overlayKeyMod, c.overlayKey, g_overlayKeyDown)) {
        g_overlay = !g_overlay;
        Log("Quad: debug overlay %s (hotkey)", g_overlay ? "on" : "off");
    }
    if (c.followGaze != g_followCfg) {
        g_followCfg = c.followGaze;
        g_follow = c.followGaze;
        Log("Quad: focus window %s (ini)", g_follow ? "follows the gaze (DFR)" : "fixed at the center (FFR)");
    }
    if (Pressed(c.gazeKeyMod, c.gazeKey, g_gazeKeyDown)) {
        g_follow = !g_follow;
        Log("Quad: focus window %s (hotkey)", g_follow ? "follows the gaze (DFR)" : "fixed at the center (FFR)");
    }
    if (c.clones != g_clonesCfg) {
        g_clonesCfg = c.clones;
        g_clonesOn = c.clones;
        Log("Quad: clones %s (ini)", g_clonesOn ? "on" : "off");
    }
    if (Pressed(c.clonesKeyMod, c.clonesKey, g_clonesKeyDown)) {
        g_clonesOn = !g_clonesOn;
        Log("Quad: clones %s (hotkey)", g_clonesOn ? "on" : "off");
    }
    if (c.taskProfile != g_profCfg) {  // on a change only: a benchmark sequence step may switch it
        g_profCfg = c.taskProfile;
        g_profOn = c.taskProfile;
        Log("Quad: task CPU profile %s (ini)", c.taskProfile ? "on" : "off");
    }
    if (c.clonesMapCache != g_mapCacheCfg) {
        g_mapCacheCfg = c.clonesMapCache;
        clones::SetMapCache(c.clonesMapCache);  // logs it
    }
    if (mvrpass::On() && c.mvrBindSkip != g_bindSkipCfg) {
        g_bindSkipCfg = c.mvrBindSkip;
        mvrpass::SetBindSkip(c.mvrBindSkip);
        Log("Quad: MVR draws bind t21..t26 only when they changed %s (ini)", c.mvrBindSkip ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrStateTrack != g_stateTrackCfg) {
        g_stateTrackCfg = c.mvrStateTrack;
        mvrpass::SetStateTrack(c.mvrStateTrack);  // logs it
    }
    if (c.mvrVelocityRecordSkip != g_vrCfg) {
        g_vrCfg = g_vrOn = c.mvrVelocityRecordSkip;
        if (g_vrOn) {
            g_vrStopped = false;
            g_vrStops = 0;
        }
        Log("Quad: focus's forward recording without its velocity sub-passes %s (ini)", g_vrOn ? "on" : "off");
    }
    if (c.queueBreakdown != g_qbCfg) {
        g_qbCfg = g_qbOn = c.queueBreakdown;
        g_qbWant = g_qbOn ? (1u << OuterL) | (1u << FocusL) : 0;
        Log("Quad: draw queue breakdown of the forward pass %s (ini; O2 step 3 diagnosis)", g_qbOn ? "on" : "off");
    }
    if (c.mvrEmptyQueue != g_emptyQueueCfg) {
        g_emptyQueueCfg = g_emptyQueue = c.mvrEmptyQueue;
        Log("Quad: focus groups with G-buffer and forward from outer get an empty draw queue %s (ini; O2 step 2 "
            "diagnosis, focus draws no transparent objects)", g_emptyQueue ? "on" : "off");
    }
    if (c.hookProfile != g_hookProfCfg) {  // on a change only: a benchmark sequence step may switch it
        g_hookProfCfg = c.hookProfile;
        hookprof::SetOn(c.hookProfile);  // logs it
    }
    if (c.hookFast != g_hookFastCfg) {
        g_hookFastCfg = c.hookFast;
        hookprof::SetFast(c.hookFast);  // logs it
    }
    if (c.focusCull != g_cullCfg) {
        g_cullCfg = c.focusCull;
        g_cullOn = c.focusCull;
        Log("Quad: focus culling %s (ini)", g_cullOn ? "on" : "off");
    }
    if (c.mirrorsEvery != g_mirrorsCfg) {
        g_mirrorsCfg = c.mirrorsEvery;
        g_mirrors.Set(c.mirrorsEvery);
        Log("Quad: the car's mirrors drawn in one frame of %d (ini)", g_mirrors.Every());
    }
    if (c.envmapEvery != g_envmapCfg) {
        g_envmapCfg = c.envmapEvery;
        g_envmap.Set(c.envmapEvery);
        Log("Quad: dynamic car reflections drawn in one frame of %d (ini)", g_envmap.Every());
    }
    if (Pressed(c.cullKeyMod, c.cullKey, g_cullKeyDown)) {
        g_cullOn = !g_cullOn;
        Log("Quad: focus culling %s (hotkey)%s", g_cullOn ? "on" : "off",
            g_cullFault ? "; STOPPED for this session after an engine fault" : g_cull.failed ? "; off after failed checks "
            "until the next track load" : "");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrKey, g_mvrKeyDown)) {
        g_mvrOn = !g_mvrOn.load();
        Log("Quad: MVR G-buffer %s (hotkey)", g_mvrOn ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrEarly != g_mvrEarlyCfg) {
        g_mvrEarlyCfg = c.mvrEarly;
        mvrpass::SetEarly(c.mvrEarly);
        Log("Quad: MVR early tasks of focus L: %s (ini)", mvrpass::EarlyName(c.mvrEarly));
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrEarlyKey, g_mvrEarlyKeyDown)) {
        mvrpass::SetEarly((mvrpass::GetEarly() + 1) % mvrpass::kEarlyModes);
        Log("Quad: MVR early tasks of focus L: %s (hotkey)", mvrpass::EarlyName(mvrpass::GetEarly()));
    }
    if (mvrpass::On() && c.mvrForward != g_mvrForwardCfg) {
        g_mvrForwardCfg = c.mvrForward;
        mvrpass::SetForward(c.mvrForward);
        Log("Quad: MVR live forward of both eyes %s (ini)", c.mvrForward ? "on" : "off");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrForwardKey, g_mvrForwardKeyDown)) {
        mvrpass::SetForward(!mvrpass::GetForward());
        Log("Quad: MVR live forward of both eyes %s (hotkey)", mvrpass::GetForward() ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrForwardDepth != g_mvrFwdDepthCfg) {
        g_mvrFwdDepthCfg = c.mvrForwardDepth;
        mvrpass::SetForwardDepth(c.mvrForwardDepth);
        Log("Quad: MVR live forward depth %s (ini)", mvrpass::ForwardDepthName(c.mvrForwardDepth));
    }
    if (mvrpass::On() && c.mvrMsColorSkip != g_mvrMsColorSkipCfg) {
        g_mvrMsColorSkipCfg = c.mvrMsColorSkip;
        mvrpass::SetMsColorSkip(c.mvrMsColorSkip);
        Log("Quad: MVR multisampled color without copy-in after a depth clear %s (ini)", c.mvrMsColorSkip ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrLiveTrackSkip != g_mvrLiveTrackCfg) {
        g_mvrLiveTrackCfg = c.mvrLiveTrackSkip;
        mvrpass::SetLiveTrackSkip(c.mvrLiveTrackSkip);
        Log("Quad: MVR focus skips its own live track map %s (ini)", c.mvrLiveTrackSkip ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrLiveTrackEarly != g_mvrLtEarlyCfg) {
        g_mvrLtEarlyCfg = c.mvrLiveTrackEarly;
        mvrpass::SetLiveTrackEarly(c.mvrLiveTrackEarly);
        Log("Quad: MVR focus's live track map early in outer's group %s (ini)", c.mvrLiveTrackEarly ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrLiveTrackMvr != g_mvrLtMvrCfg) {
        g_mvrLtMvrCfg = c.mvrLiveTrackMvr;
        mvrpass::SetLiveTrackMvr(c.mvrLiveTrackMvr);
        Log("Quad: MVR focus's live track map as view 1 of outer's CLiveTrackRender %s (ini)",
            mvrpass::LiveTrackMvrName(c.mvrLiveTrackMvr));
    }
    if (mvrpass::On() && c.mvrFourMvr != g_mvrFourMvrCfg) {
        g_mvrFourMvrCfg = c.mvrFourMvr;
        mvrpass::SetFourPairs(c.mvrFourMvr);
    }
    if (mvrpass::On() && c.mvrFourViews != g_mvrFourCfg) {
        g_mvrFourCfg = c.mvrFourViews;
        mvrpass::SetFourViews(c.mvrFourViews);
    }
    if (mvrpass::On() && c.mvrForwardTransparent != g_mvrFwdTCfg) {
        g_mvrFwdTCfg = c.mvrForwardTransparent;
        mvrpass::SetForwardTransparent(c.mvrForwardTransparent);
        Log("Quad: MVR focus's transparent objects from outer's CForwardRender %s (ini)",
            c.mvrForwardTransparent == 2 ? "on" : c.mvrForwardTransparent ? "on, always copying" : "off");
    }
    if (mvrpass::On() && c.mvrForwardTransparentLate != g_mvrFwdTLateCfg) {
        g_mvrFwdTLateCfg = c.mvrForwardTransparentLate;
        mvrpass::SetForwardTransparentLate(c.mvrForwardTransparentLate);
        Log("Quad: MVR focus keeps its late objects with O3 %s (ini)", c.mvrForwardTransparentLate ? "on" : "off");
    }
    // O3: the game's TAA (not DLSS) reads a mask of the objects the forward pass draws, which view 1 does not draw.
    if (mvrpass::On())
        mvrpass::SetTransparentDlssWhy(dlaa::DlssNow() ? nullptr : "DLSS does not stand in for the game's TAA");
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrLiveTrackSkipKey, g_mvrLiveTrackKeyDown)) {
        mvrpass::SetLiveTrackSkip(!mvrpass::GetLiveTrackSkip());
        Log("Quad: MVR focus skips its own live track map %s (hotkey)", mvrpass::GetLiveTrackSkip() ? "on" : "off");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrMsColorSkipKey, g_mvrMsColorSkipKeyDown)) {
        mvrpass::SetMsColorSkip(!mvrpass::GetMsColorSkip());
        Log("Quad: MVR multisampled color without copy-in after a depth clear %s (hotkey)",
            mvrpass::GetMsColorSkip() ? "on" : "off");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrForwardDepthKey, g_mvrFwdDepthKeyDown)) {
        mvrpass::SetForwardDepth((mvrpass::GetForwardDepth() + 1) % mvrpass::kForwardDepthModes);
        Log("Quad: MVR live forward depth %s (hotkey)", mvrpass::ForwardDepthName(mvrpass::GetForwardDepth()));
    }
    if (mvrpass::On() && c.mvrVelocity != g_mvrVelocityCfg) {
        g_mvrVelocityCfg = c.mvrVelocity;
        mvrmotion::SetEnabled(c.mvrVelocity);
        Log("Quad: MVR focus motion vectors from outer %s (ini)", c.mvrVelocity ? "on" : "off");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrVelocityKey, g_mvrVelocityKeyDown)) {
        mvrmotion::SetEnabled(!mvrmotion::Enabled());
        Log("Quad: MVR focus motion vectors from outer %s (hotkey)", mvrmotion::Enabled() ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrVelocitySkip != g_mvrVelSkipCfg) {
        g_mvrVelSkipCfg = c.mvrVelocitySkip;
        mvrpass::SetVelocitySkip(c.mvrVelocitySkip);
        Log("Quad: MVR focus velocity pass skipped with outer's vectors %s (ini)", c.mvrVelocitySkip ? "on" : "off");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrVelocitySkipKey, g_mvrVelSkipKeyDown)) {
        mvrpass::SetVelocitySkip(!mvrpass::GetVelocitySkip());
        Log("Quad: MVR focus velocity pass skipped with outer's vectors %s (hotkey)",
            mvrpass::GetVelocitySkip() ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrGbufferPs != g_mvrGbufPsCfg) {
        g_mvrGbufPsCfg = c.mvrGbufferPs;
        mvrpass::SetGbufferPs(c.mvrGbufferPs);
        Log("Quad: MVR G-buffer pixel shaders with view 1's rows and live track map %s (ini)",
            c.mvrGbufferPs ? "on" : "off");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrGbufferPsKey, g_mvrGbufPsKeyDown)) {
        mvrpass::SetGbufferPs(!mvrpass::GetGbufferPs());
        Log("Quad: MVR G-buffer pixel shaders with view 1's rows and live track map %s (hotkey)",
            mvrpass::GetGbufferPs() ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrDirectExtract != g_mvrDirectCfg) {
        g_mvrDirectCfg = c.mvrDirectExtract;
        mvrpass::SetDirectExtract(c.mvrDirectExtract);
        Log("Quad: MVR G-buffer corners straight into focus's clones %s (ini)", c.mvrDirectExtract ? "on" : "off");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrDirectExtractKey, g_mvrDirectKeyDown)) {
        mvrpass::SetDirectExtract(!mvrpass::GetDirectExtract());
        Log("Quad: MVR G-buffer corners straight into focus's clones %s (hotkey)",
            mvrpass::GetDirectExtract() ? "on" : "off");
    }
    if (mvrpass::On() && c.mvrNativeTargets != g_mvrNativeCfg) {
        g_mvrNativeCfg = c.mvrNativeTargets;
        mvrpass::SetNativeTargets(c.mvrNativeTargets);
        Log("Quad: MVR targets as the game's own two-slice arrays %s (ini)", c.mvrNativeTargets ? "on" : "off");
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrNativeKey, g_mvrNativeKeyDown)) {
        mvrpass::SetNativeTargets(!mvrpass::GetNativeTargets());
        Log("Quad: MVR targets as the game's own two-slice arrays %s (hotkey; off: copies of slice 0 in and back)",
            mvrpass::GetNativeTargets() ? "on" : "off");
    }
    g_mapFrame = g_mapNext;
    mvrpass::SetTaskMapFrame(g_mapFrame);
    g_mapNext = false;
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrMapKey, g_mvrMapKeyDown)) {
        g_mapNext = true;
        Log("Quad: MVR task map with PS resources in the next frame (hotkey; early tasks: %s)",
            mvrpass::EarlyName(mvrpass::GetEarly()));
    }
    if (mvrpass::On() && Pressed(c.mvrKeyMod, c.mvrModeKey, g_mvrModeKeyDown)) {
        using M = mvrpass::Mode;
        const M now = mvrpass::GetMode();
        const M next = now == M::Skip ? M::SkipRaw : now == M::SkipRaw ? M::NoDepth
                       : now == M::NoDepth ? M::OuterOnly : M::Skip;
        mvrpass::SetMode(next);
        Log("Quad: MVR G-buffer mode %s (hotkey)", mvrpass::ModeName(next));
    }
    if (c.sunEffects != g_sunCfg) {
        g_sunCfg = c.sunEffects;
        g_sunOn = c.sunEffects;
        Log("Quad: sun effects from outer %s (ini)", g_sunOn ? "on" : "off");
    }
    if (Pressed(c.sunKeyMod, c.sunKey, g_sunKeyDown)) {
        g_sunOn = !g_sunOn;
        Log("Quad: sun effects from outer %s (hotkey)", g_sunOn ? "on" : "off");
    }
    if (c.taaViews != g_taaCfg) {
        g_taaCfg = c.taaViews;
        g_taaOn = c.taaViews;
        Log("Quad: own TAA state of the focus views %s (ini)", g_taaOn ? "on" : "off");
    }
    if (Pressed(c.taaViewsKeyMod, c.taaViewsKey, g_taaKeyDown)) {
        g_taaOn = !g_taaOn;
        Log("Quad: own TAA state of the focus views %s (hotkey)", g_taaOn ? "on" : "off");
    }
    if (c.taaMotionFix != g_motionFixCfg) {
        g_motionFixCfg = c.taaMotionFix;
        taaviews::SetMotionFix(c.taaMotionFix);
        Log("Quad: focus TAA history kept while the image moves %s (ini)", c.taaMotionFix ? "on" : "off");
    }
    if (Pressed(c.taaViewsKeyMod, c.taaMotionFixKey, g_motionFixKeyDown)) {
        taaviews::SetMotionFix(!taaviews::GetMotionFix());
        Log("Quad: focus TAA history kept while the image moves %s (hotkey)", taaviews::GetMotionFix() ? "on" : "off");
    }
    if (Pressed(c.freezeKeyMod, c.freezeKey, g_freezeKeyDown)) {
        g_gazeFrozen = !g_gazeFrozen;
        Log("Quad: gaze %s (hotkey), NDC L (%.3f, %.3f) R (%.3f, %.3f)%s", g_gazeFrozen ? "FROZEN" : "live",
            g_gaze[0][0], g_gaze[0][1], g_gaze[1][0], g_gaze[1][1], g_gazeOk ? "" : ", no valid gaze");
    }
    if (Pressed(c.outerKeyMod, c.outerKey, g_outerKeyDown)) {
        if (g_autoOuter[0]) {
            Log("Quad: outer-only hotkey: back to quad, watchdog reason cleared (%s)", g_autoOuter);
            g_autoOuter[0] = 0;
            g_userOuter = false;
        } else {
            g_userOuter = !g_userOuter;
            const char* na = !g_execPatched     ? "; NOT AVAILABLE: the task executor is not patched"
                             : !g_skipSet.load() ? "; NOT AVAILABLE for this graph: focus tasks not recognized (see the "
                                                   "builder lines)"
                                                 : "";
            Log("Quad: %s (hotkey)%s", g_userOuter ? "outer only requested" : "quad requested", na);
        }
        g_noComposeRun = 0;
    }
    if (g_skipSet.load() && !GroupsAliveLocked()) {
        ClearGroups();
        Log("Quad: focus task groups gone (frame %llu); nothing skipped until the next builder call",
            (unsigned long long)g_frameNo);
    }
    const bool want = g_userOuter || g_autoOuter[0];
    const bool skip = want && g_execPatched && g_skipSet.load();
    if (skip != g_frameSkip)
        Log("Quad: frame %llu %s", (unsigned long long)g_frameNo,
            skip ? (g_autoOuter[0] ? "OUTER ONLY (watchdog)" : "OUTER ONLY (hotkey)") : "quad");
    g_frameSkip = skip;
    g_skip = skip;
}

void HandleShotLocked() {
    if (g_shotFrame) {
        g_shotFrame = false;
        shots::End(gpu::Context());
    }
    const Config& c = Cfg();
    bool down = c.shotKey && (GetAsyncKeyState(c.shotKey) & 0x8000) &&
                (!c.shotKeyMod || (GetAsyncKeyState(c.shotKeyMod) & 0x8000));
    bool pressed = down && !g_keyWasDown;
    g_keyWasDown = down;
    bool autoShot = !g_autoShotDone && c.shotAutoS > 0 && g_firstFocusMs >= 0 &&
                    NowMs() - g_firstFocusMs >= c.shotAutoS * 1000.0;
    bool benchShot = false;
    if (c.shotBenchS > 0 && !pressed && !autoShot) {
        uint32_t run = 0;
        const double ms = g_in.benchMs;
        run = g_in.benchRun;
        if (ms >= 0 && run != g_benchShotRun) {
            g_benchShotRun = run;
            g_benchShots = 0;
        }
        benchShot = ms >= 0 && !shots::Active() && ms >= (g_benchShots + 1) * c.shotBenchS * 1000.0;
        if (benchShot) ++g_benchShots;
    }
    if (!pressed && !autoShot && !benchShot) return;
    if (autoShot) g_autoShotDone = true;
    const char* why = autoShot ? "shot_auto_s" : benchShot ? "shot_bench_s" : "hotkey";
    // The blend band may have changed (live reload).
    for (int i = 0; i < 2; ++i) g_shotPairs[3 + i].inset = SharpInsetLocked();
    // Diagnostics (M7.4): focus's clones join the shot, grabbed at the end of focus L.
    const int dumps =
        c.shotClones ? clones::ListForShot(clones::Focus, g_dumpRes, g_dumpNames, kShotImages - kShotFixed) : 0;
    for (int i = 0; i < dumps; ++i) g_shotNames[kShotFixed + i] = g_dumpNames[i];
    g_shotCount = kShotFixed + dumps;
    g_shotCount += fgsource::PrepareShot(g_shotNames, g_shotCount, kShotImages - g_shotCount);
    g_allPairCount = (int)std::size(g_shotPairs);
    std::copy(std::begin(g_shotPairs), std::end(g_shotPairs), g_allPairs);
    if (gpu::Context() && g_graph.ok && !shots::Active()) {
        // MVR gate B7: its images after the clones' (outer L's G-buffer pass once more with MVR in this frame).
        int pairs = 0;
        g_shotCount += mvrpass::PrepareShot(g_shotNames, g_shotCount, kShotImages - g_shotCount,
                                            g_allPairs + g_allPairCount, kMvrPairs, &pairs);
        g_allPairCount += pairs;
    }
    if (!gpu::Context() || !g_graph.ok) {
        Log("Quad: shot (%s) skipped: no focus groups or no D3D11 device yet", why);
    } else if (!shots::Begin(g_shotNames, g_shotCount, g_allPairs, g_allPairCount)) {
        mvrpass::CancelShot();
        Log("Quad: shot (%s) skipped: the previous one is still being written", why);
    } else {
        g_shotFrame = true;
        Log("Quad: shot (%s) in frame %llu", why, (unsigned long long)g_frameNo + 1);
        // MVR jitter diagnosis (B9c): which contexts set which projection offset in the shot frame.
        if (c.dlaa && c.mvrForwardTest) dlaa::TraceJitter(64);
    }
}

void ReleaseCopies() {
    for (Copy& c : g_copy) {
        if (c.tex) c.tex->Release();
        c = Copy{};
    }
}

// Right after a group's CEndEye the right Submit texture holds its image; the later groups overwrite it.
void CopyLocked(int k, ID3D11Resource* res) {
    Copy& c = g_copy[k];
    ID3D11DeviceContext* imm = gpu::Context();
    if (!imm || c.failed) return;
    ID3D11Texture2D* src = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&src)) || !src) return;
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    const bool eyeSize = (d.Width == g_focus.gameW && d.Height == g_focus.gameH) ||
                         (d.Width == g_focus.outerW && d.Height == g_focus.outerH) ||
                         (d.Width == g_focus.focusTexW && d.Height == g_focus.focusTexH);
    if (!eyeSize) {
        // Not an eye texture (the desktop mirror after leaving the race in the first M4.3 run).
        if (!c.sizeLogged) {
            c.sizeLogged = true;
            Log("Quad: %s output %u x %u fmt %d is not the game's, outer's or focus's size; no copy", kCopyNames[k], d.Width,
                d.Height, (int)d.Format);
        }
        src->Release();
        return;
    }
    D3D11_TEXTURE2D_DESC have{};
    if (c.tex) c.tex->GetDesc(&have);
    if (c.tex && (have.Width != d.Width || have.Height != d.Height || have.Format != d.Format ||
                  have.MipLevels != d.MipLevels || have.ArraySize != d.ArraySize)) {
        c.tex->Release();
        c.tex = nullptr;
    }
    if (!c.tex) {
        D3D11_TEXTURE2D_DESC n = d;
        n.Usage = D3D11_USAGE_DEFAULT;
        n.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        n.CPUAccessFlags = 0;
        n.MiscFlags = 0;
        ID3D11Device* dev = nullptr;
        imm->GetDevice(&dev);
        HRESULT hr = dev ? dev->CreateTexture2D(&n, nullptr, &c.tex) : E_FAIL;
        if (dev) dev->Release();
        if (FAILED(hr) || !c.tex) {
            c.tex = nullptr;
            c.failed = true;
            Log("Quad: cannot create the %s copy %u x %u fmt %d (0x%08lX)", kCopyNames[k], d.Width, d.Height,
                (int)d.Format, (unsigned long)hr);
            src->Release();
            return;
        }
        Log("Quad: %s copy %p (%u x %u fmt %d, game texture bind flags 0x%X)", kCopyNames[k], (void*)c.tex, d.Width,
            d.Height, (int)d.Format, d.BindFlags);
    }
    imm->CopyResource(c.tex, src);
    c.frame = true;
    src->Release();
}

void NoComposeLocked(int e, const char* why) {
    if (strcmp(g_noCompose[e], why) == 0) return;
    snprintf(g_noCompose[e], sizeof(g_noCompose[e]), "%s", why);
    Log("Quad: %s eye without the composition (%s): outer only at the game's render size%s", e ? "right" : "left", why,
        e ? " if this frame's outer R copy exists" : "");
}

// The composed eye for this Submit, or null (the reason logged once). Outer L is the left Submit texture, outer R the
// copy from its CEndEye; focus L the copy from its CEndEye, focus R what its CEndEye wrote.
// The sources must be this frame's images: outer L in the left Submit texture; outer R, focus L and focus R one after
// another in the right one (the copies were taken from it at their CEndEye). Review finding 6 (M4). With clones (M7.3,
// M7.4) a group writes the clone of its Submit texture instead (outer's and focus's are different clones).
bool OutputsMatchLocked(int e, void* submitTex) {
    void* right = g_run[OuterR].out;
    void* focus = g_run[FocusR].out;
    if (!right || !focus || g_run[FocusL].out != focus || clones::Original(focus) != clones::Original(right))
        return false;
    return clones::Original(e ? right : g_run[OuterL].out) == submitTex;
}

// The size of a 2D texture.
bool TexSize(void* res, uint32_t& w, uint32_t& h) {
    ID3D11Texture2D* t = nullptr;
    if (!res || FAILED(static_cast<IUnknown*>(res)->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) || !t)
        return false;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    t->Release();
    w = d.Width;
    h = d.Height;
    return true;
}

// Without the Submit textures (an entry whose runtime composes): this frame's outputs fit together, outer L in its
// own texture, outer R, focus L and focus R in one other (or its clones).
bool OutputsConsistentLocked() {
    void* left = g_run[OuterL].out;
    void* right = g_run[OuterR].out;
    void* focus = g_run[FocusR].out;
    if (!left || !right || !focus || g_run[FocusL].out != focus || clones::Original(focus) != clones::Original(right))
        return false;
    return clones::Original(left) != clones::Original(right);
}

// One eye's sources of this frame for the composition or TakeViews. `game` holds a reference (outer L's or focus R's
// output), the other two point at it or at this frame's copy.
struct EyeSrc {
    ID3D11Texture2D* game = nullptr;
    ID3D11Texture2D* outer = nullptr;
    ID3D11Texture2D* focus = nullptr;
    EyeLayout l;  // the grid, the texture sizes and the window; no edge or overlay
};

// Eye e's outer and focus of this frame, or why not. `submitTex`: the eye's Submit texture, which the groups must have
// written; null: their outputs must fit together (OutputsConsistentLocked).
const char* ViewsLocked(int e, void* submitTex, EyeSrc& v) {
    const Copy& copy = g_copy[e ? CopyOuterR : CopyFocusL];
    if (!gpu::Context()) return "no D3D11 device yet";
    if (g_began != 0xF || g_ended != 0xF) return "not all four eye groups ran in this frame";
    if (submitTex && !OutputsMatchLocked(e, submitTex)) return "the eye groups did not write this frame's Submit textures";
    if (!submitTex && !OutputsConsistentLocked()) return "the eye groups' outputs of this frame do not fit together";
    if (!g_run[e ? FocusR : FocusL].projected) return "no focus projection in this frame";
    if (!copy.frame || !copy.tex) return e ? "no outer R copy in this frame" : "no focus L copy in this frame";
    // Left eye: outer L is what its CEndEye wrote (the left Submit texture, or its clone). Right eye: focus R is what its
    // CEndEye wrote (the right Submit texture, or its clone).
    void* src = e ? g_run[FocusR].out : g_run[OuterL].out;
    ID3D11Texture2D* game = nullptr;
    if (FAILED(static_cast<IUnknown*>(src)->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&game)) || !game)
        return e ? "the focus R output is not an ID3D11Texture2D" : "the outer L output is not an ID3D11Texture2D";
    ID3D11Texture2D* outerTex = e ? copy.tex : game;
    ID3D11Texture2D* focusTex = e ? game : copy.tex;
    const focus::Geometry& g = g_focus.geo;
    EyeLayout& l = v.l;
    l.gridW = g.gridW;
    l.gridH = g.gridH;
    // The sizes the groups rendered at: their own with clones (M7.4), else the game's.
    if (!TexSize(outerTex, l.outerW, l.outerH) || !TexSize(focusTex, l.focusTexW, l.focusTexH)) {
        game->Release();
        return "no size of the outer or focus texture";
    }
    l.focusW = g.focusW;
    l.focusH = g.focusH;
    // The window the eye's focus group rendered (this frame's, checked above through `projected`).
    const Run& foc = g_run[e ? FocusR : FocusL];
    l.x0 = foc.x0;
    l.y0 = foc.y0;
    v.game = game;
    v.outer = outerTex;
    v.focus = focusTex;
    return nullptr;
}

ID3D11Texture2D* ComposeLocked(int e, void* tex, bool fullBounds) {
    ID3D11DeviceContext* imm = gpu::Context();
    const char* why = nullptr;
    EyeSrc v;
    if (!imm)
        why = "no D3D11 device yet";
    else if (g_began != 0xF || g_ended != 0xF)
        why = "not all four eye groups ran in this frame";
    else if (!fullBounds)
        why = "Submit with texture bounds";
    else if (!g_composer.draw)
        why = "no composition in this entry";
    else
        why = ViewsLocked(e, tex, v);
    if (why) {
        NoComposeLocked(e, why);
        return nullptr;
    }
    ID3D11Texture2D* game = v.game;
    ID3D11Texture2D* outerTex = v.outer;
    ID3D11Texture2D* focusTex = v.focus;
    const focus::Geometry& g = g_focus.geo;
    EyeLayout l = v.l;
    const Config& c = Cfg();
    l.marginPx = (float)c.quadMarginPx;
    l.smoothen = nr::Smoothen(c.smoothen);  // the ini's, the settings panel's or the NR test step's
    l.legacyEdge = c.legacyEdge;
    l.featherPx = (float)c.quadFeatherPx;
    l.overlay = g_overlay;
    l.filter = c.focusSharpening ? 1 + (int)c.focusSharpeningFilter : 0;
    l.filterStrength = c.focusSharpeningStrength;
    if (g_gazeOk) {
        // NDC of the full eye projection (x right, y up) to grid pixels (row 0 at the top).
        l.gazeMode = g_gazeFrozen ? 2 : 1;
        l.gazeX = (g_gaze[e][0] + 1) * 0.5f * g.gridW;
        l.gazeY = (1 - g_gaze[e][1]) * 0.5f * g.gridH;
    }
    // [nr] mode=final: the finished focus image (and with [nr] outer the outer image) through NVIDIA's NR model;
    // compose reads NR's copies (same size and format), the game's textures stay as they are.
    if (nr::WantedFinal()) {
        // The right eye's finished images for the left eye's call (one evaluation for the frame with [nr] batch=1):
        // focus R is what its CEndEye wrote, outer R this frame's copy.
        ID3D11Texture2D* rightFocus = nullptr;
        ID3D11Texture2D* rightOuter = nullptr;
        if (e == 0 && g_run[FocusR].out)
            static_cast<IUnknown*>(g_run[FocusR].out)->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&rightFocus);
        if (e == 0 && g_copy[CopyOuterR].frame) rightOuter = g_copy[CopyOuterR].tex;
        nr::ProcessFinal(imm, e, focusTex, outerTex, rightFocus, rightOuter);
        if (rightFocus) rightFocus->Release();
    }
    const gpu::Phase phase = e ? gpu::ComposeR : gpu::ComposeL;
    gpu::Begin(phase);
    ID3D11Texture2D* out = g_composer.draw(imm, e, outerTex, focusTex, l);
    gpu::End(phase);
    game->Release();
    if (!out) NoComposeLocked(e, "composition failed, see the Compose line");
    return out;
}

// ---------------------------------------------------------------- engine detours

using Fn4 = void*(__fastcall*)(void*, void*, void*, void*);
Fn4 o_builder = nullptr, o_beginCtor = nullptr, o_endCtor = nullptr, o_bonnetCtor = nullptr, o_addTask = nullptr;
Fn4 o_beginExec = nullptr, o_endExec = nullptr;

void* __fastcall D_Builder(void* a, void* b, void* c, void* d) {
    // Not gated by the fault flag: the restore, and after a fault the graph stays empty (no focus groups).
    Guard("builder", [&] {
        std::lock_guard lock(g_m);
        ++g_builderCalls;
        RestoreLocked();
        g_graph = Graph{};
        ClearGroups();  // the old graph's tasks are freed in the builder
        g_adds.clear();
        g_focus.projFailed = false;
        g_focus.projMisses = 0;
        g_focus.missLogged = false;
        g_cull = Cull{};
        if (g_autoOuter[0]) {
            Log("Quad: new graph: watchdog outer only cleared (%s)", g_autoOuter);
            g_autoOuter[0] = 0;
        }
        g_noComposeRun = 0;
        // After a fault the new graph is built without the focus groups: outer only at the focus size.
        if (g_fault.load() && g_patched) {
            g_patched = !WritePatch(false);
            Log("Quad: builder call after an exception: %s", g_patched ? "builder patch could not be removed"
                                                                       : "no focus groups in this graph (outer only)");
        }
    });
    t_inBuilder = true;
    t_buildGroup = -1;
    void* r = o_builder(a, b, c, d);
    t_inBuilder = false;
    t_buildGroup = -1;
    Safe("builder (after)", [&] {
        std::lock_guard lock(g_m);
        Graph& gr = g_graph;
        gr.ok = !gr.unexpected && gr.begins == kGroups && gr.ends == kGroups;
        for (int g = 0; g < kGroups; ++g) gr.ok &= gr.begin[g] && gr.end[g];
        Log("Quad: builder call %d: %d CBeginEye, %d CEndEye, %d CCaptureBonnetReflection; groups (CBeginEye/CEndEye): "
            "outer L %p/%p, outer R %p/%p, focus L %p/%p, focus R %p/%p; %s",
            g_builderCalls, gr.begins, gr.ends, gr.bonnets, gr.begin[0], gr.end[0], gr.begin[1], gr.end[1], gr.begin[2],
            gr.end[2], gr.begin[3], gr.end[3],
            gr.ok ? "focus groups ready" : "UNEXPECTED graph: focus swaps off (the focus groups render the right eye)");
        BuildSkipSetLocked();
        BuildProfileLocked();
        g_adds.clear();
        g_adds.shrink_to_fit();
    });
    return r;
}

// Views 3 and 4 do not fit the render context arrays: inside the builder their tasks get view 2. The mapping does not
// depend on the fault flag, so a fault never lets view 3 or 4 reach the engine.
void* MapView(void* view) {
    int v = (int)(intptr_t)view;
    return t_inBuilder && v > kFocusView ? (void*)(intptr_t)kFocusView : view;
}

void* __fastcall D_BeginCtor(void* task, void* ctx, void* view, void* d) {
    void* r = o_beginCtor(task, ctx, MapView(view), d);
    if (t_inBuilder) {
        Safe("CBeginEye ctor", [&] {
            std::lock_guard lock(g_m);
            int i = g_graph.begins++;
            int v = (int)(intptr_t)view;
            t_buildGroup = i < kGroups ? i : -1;
            if (i < kGroups) g_graph.begin[i] = task;
            if (i >= kGroups || v != i + 1) {
                g_graph.unexpected = true;
                Log("Quad: unexpected CBeginEye(%d) as eye task %d in the builder", v, i + 1);
            }
        });
    }
    return r;
}

void* __fastcall D_EndCtor(void* task, void* ctx, void* view, void* d) {
    void* r = o_endCtor(task, ctx, view, d);
    if (t_inBuilder) {
        Safe("CEndEye ctor", [&] {
            std::lock_guard lock(g_m);
            ++g_graph.ends;
            int g = t_buildGroup;
            if (g >= 0 && !g_graph.end[g]) {
                g_graph.end[g] = task;
            } else {
                g_graph.unexpected = true;
                Log("Quad: unexpected CEndEye(%d) in the builder (group %d)", (int)(intptr_t)view, g + 1);
            }
        });
    }
    return r;
}

// Inside the builder every "add task" call is recorded: the focus groups' tasks for the outer-only switch.
void* __fastcall D_AddTask(void* group, void* task, void* c, void* d) {
    if (t_inBuilder) {
        Safe("add task", [&] {
            std::lock_guard lock(g_m);
            if (g_adds.size() < kMaxAdds) g_adds.push_back({group, task});
        });
    }
    return o_addTask(group, task, c, d);
}

void* __fastcall D_BonnetCtor(void* task, void* ctx, void* view, void* d) {
    void* r = o_bonnetCtor(task, ctx, MapView(view), d);
    if (t_inBuilder) {
        Safe("CCaptureBonnetReflection ctor", [&] {
            std::lock_guard lock(g_m);
            ++g_graph.bonnets;
        });
    }
    return r;
}

// A convergence read of this frame, prepared at outer L's CEndEye under the lock and made after it.
struct FixationRequest {
    bool on = false;
    fixdepth::Request req;
    double tanX = 0, tanY = 0;
    bool aimed = false;
};

void FixationPrepareLocked(FixationRequest& f) {
    g_fixWatch = false;
    ID3D11Texture2D* tex = nullptr;
    {
        std::lock_guard lock(g_fixM);
        tex = g_fixTex;
        g_fixTex = nullptr;
        f.req.slice = g_fixSlice;
    }
    if (!g_fixSink.load(std::memory_order_relaxed) || !g_focus.on) {
        if (tex) tex->Release();
        return;
    }
    f.on = true;
    f.req.linear = tex;  // the request owns the reference
    f.req.viewW = g_focus.outerW;
    f.req.viewH = g_focus.outerH;
    const focus::Eye& e = WindowEyeLocked(0);
    {
        std::lock_guard lock(g_fixM);
        f.aimed = g_fixAimValid;
        f.tanX = g_fixAimValid ? g_fixAim[0] : 0.5 * (e.fl + e.fr);
        f.tanY = g_fixAimValid ? g_fixAim[1] : 0.5 * (e.fb + e.ft);
        f.req.farM = g_fixFar;
    }
    // Outer L covers the eye's frustum: l .. r left to right, b (upper) .. t (lower) top to bottom.
    const double u = e.r != e.l ? (f.tanX - e.l) / (e.r - e.l) : 0.5;
    const double v = e.b != e.t ? (e.b - f.tanY) / (e.b - e.t) : 0.5;
    f.req.px = (int32_t)std::floor(u * g_focus.outerW);
    f.req.py = (int32_t)std::floor(v * g_focus.outerH);
    // The core's 3 x 3 grid reads every other output texel: about the view's width / 150 apart in outer.
    f.req.halfStep = (int32_t)std::max(1u, g_focus.outerW / 300);
}

void NoteFixationWhy(const char* why) {
    if (strcmp(why, g_fixWhy) == 0) return;
    snprintf(g_fixWhy, sizeof g_fixWhy, "%s", why);
    Log("Quad: convergence: frame %llu without a depth read (%s)", (unsigned long long)g_frameNo, why);
}

// Render thread, after outer L's CEndEye and outside the lock (the sink's work goes through this module's hooks).
void ReadFixation(FixationRequest& f) {
    Guard("convergence read", [&] {
        const FixationSink sink = g_fixSink.load(std::memory_order_relaxed);
        if (!sink) return;
        if (!f.req.linear) {
            g_fixNoDepth.fetch_add(1, std::memory_order_relaxed);
            NoteFixationWhy("no G-buffer bind with a linear depth in outer L's group");
            return;
        }
        if (!g_fixDepthLogged) {
            g_fixDepthLogged = true;
            Log("Quad: convergence: outer L's linear depth is %s, slice %u; outer %ux%u, far plane %.0f m",
                DescribeTex(f.req.linear).c_str(), f.req.slice, f.req.viewW, f.req.viewH, f.req.farM);
        }
        const char* why = nullptr;
        ID3D11Texture2D* depth = fixdepth::Make(gpu::Context(), f.req, &why);
        if (!depth) {
            g_fixFailed.fetch_add(1, std::memory_order_relaxed);
            NoteFixationWhy(why ? why : "not made");
            return;
        }
        g_fixWhy[0] = 0;
        FixationRead r;
        r.depth = depth;
        r.rect[2] = r.rect[3] = fixdepth::kSize;
        r.px = r.py = fixdepth::kSize / 2;
        r.step = 2;
        r.tanX = f.tanX;
        r.tanY = f.tanY;
        r.a = 0;
        r.b = fixdepth::kNearM;
        r.outerPx = f.req.px;
        r.outerPy = f.req.py;
        if (!g_fixReadLogged) {
            g_fixReadLogged = true;
            Log("Quad: convergence: first read in frame %llu at outer L texel %d,%d (%s %.4f %.4f), grid step %d",
                (unsigned long long)g_frameNo, f.req.px, f.req.py, f.aimed ? "aim" : "the left window's centre",
                f.tanX, f.tanY, 2 * f.req.halfStep);
        }
        sink(r);
        g_fixReads.fetch_add(1, std::memory_order_relaxed);
    });
    if (f.req.linear) f.req.linear->Release();
    f.req.linear = nullptr;
}

void* __fastcall D_BeginExec(void* task, void* b, void* c, void* d) {
    if (const GroupsSink sink = g_groupsSink.load(std::memory_order_relaxed)) {
        bool first = false;
        Safe("CBeginEye (first)", [&] {
            std::lock_guard lock(g_m);
            first = g_graph.ok && Find(g_graph.begin, task) == OuterL;
        });
        if (first) sink();
    }
    Safe("CBeginEye", [&] {
        std::lock_guard lock(g_m);
        int g = Find(g_graph.begin, task);
        if (g < 0) return;
        g_renderTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        hookprof::SetGroup(g);
        if (g_swap.ctx) {  // the previous group did not end
            ++g_st.lateRestores;
            RestoreLocked();
        }
        Run& r = g_run[g];
        r = Run{};
        r.t0 = NowMs();
        g_began |= 1u << g;
        gpu::Begin((gpu::Phase)g);  // the groups and the GPU phases have the same order
        dlaa::BeginGroup(g);        // its own DLSS history per eye group
        samplers::BeginGroup(g, gpu::Context());
        // The eye of this group's focus work (outer R's group runs focus R's early tasks and forward pass): focus R's
        // clones are its twins (B9d).
        clones::SetFocusEye(g == OuterR || g == FocusR ? 1 : 0);
        if (!g_graph.ok) return;
        // The groups run in build order; a task without its predecessors in this frame is a stale address (the race
        // graph is gone and the menu reuses the memory).
        const unsigned before = (1u << g) - 1;
        if ((g_ended & before) != before) return;
        if (g < FocusL) MvrWindowLocked(g);
        if (g == OuterL) FourEyesLocked((const uint8_t*)task);
        if (g == OuterL && g_fixSink.load(std::memory_order_relaxed)) {
            {
                std::lock_guard fixLock(g_fixM);
                if (g_fixTex) g_fixTex->Release();
                g_fixTex = nullptr;
            }
            g_fixBeginTid = GetCurrentThreadId();
            g_fixMinW = g_focus.outerW;
            g_fixMinH = g_focus.outerH;
            g_fixWatch = true;
        }
        if (g < FocusL) {
            clones::BeginGroup(gpu::Context(), clones::Outer);
            if (g == OuterR) mvrpass::OuterRBegin();
            sunfx::BeginGroup(g, 0, 0, 1, 1);
            taaviews::BeginGroup(g);  // outer: only the shot-frame dump
            windscreen::BeginGroup(false);
            return;
        }
        if (g_firstFocusMs < 0) {
            g_firstFocusMs = NowMs();
            Log("Quad: first frame with focus groups (frame %llu, thread %lu)", (unsigned long long)g_frameNo,
                GetCurrentThreadId());
        }
        uint8_t* ctx = *(uint8_t**)((uint8_t*)task + g_taskCtx);
        int view = *(int*)((uint8_t*)task + g_taskView);
        if (!ctx || view != kFocusView) return;
        SwapInLocked(ctx, g, kSourceView[g], r);
        mvrpass::FocusGroup(g - FocusL, r.projected);
        clones::BeginGroup(gpu::Context(), clones::Focus);
        mvrpass::FocusGroupIn(g - FocusL);
        taaviews::BeginGroup(g);
        windscreen::BeginGroup(true);
        // The focus window as a part of outer (which covers the whole grid); without the focus projection the
        // group renders outer's view.
        const focus::Geometry& geo = g_focus.geo;
        if (r.projected && geo.gridW && geo.gridH)
            sunfx::BeginGroup(g, (float)r.x0 / geo.gridW, (float)r.y0 / geo.gridH, (float)geo.focusW / geo.gridW,
                              (float)geo.focusH / geo.gridH);
        else
            sunfx::BeginGroup(g, 0, 0, 1, 1);
    });
    return o_beginExec(task, b, c, d);
}

void* __fastcall D_EndExec(void* task, void* b, void* c, void* d) {
    mvrpass::EyeGroupEnd();  // B19: the group's draws are over
    sunfx::EndGroup();  // before CEndEye's copies and the desktop mirror
    windscreen::EndGroup();
    dlaa::EndGroup();
    samplers::EndGroup();
    t_inEndEye = true;
    t_endRes = nullptr;
    void* r = o_endExec(task, b, c, d);
    t_inEndEye = false;
    ID3D11Resource* res = t_endRes;
    t_endRes = nullptr;
    FixationRequest fix;
    // Not gated by the fault flag: without the restore focus R would render with the left eye's data.
    Guard("CEndEye", [&] {
        std::lock_guard lock(g_m);
        int g = Find(g_graph.end, task);
        if (g < 0) return;
        EmptyQueueRestoreLocked(g);
        VelocityRecordEndLocked(g);
        if (g_swap.ctx && g_swap.group == g) RestoreLocked();
        if (g == OuterR) mvrpass::OuterREnd();
        clones::EndGroup(gpu::Context());  // no-op without its BeginGroup
        taaviews::EndGroup();              // no-op without its BeginGroup
        if (g_fault.load(std::memory_order_relaxed)) return;
        Run& run = g_run[g];
        run.t1 = NowMs();
        g_ended |= 1u << g;
        gpu::End((gpu::Phase)g);
        run.out = res;
        if (g == OuterL && g_fixSink.load(std::memory_order_relaxed)) FixationPrepareLocked(fix);
        if (!res) return;
        if (g == OuterL && g_watchCtx && !g_eyeSeen.load(std::memory_order_relaxed) && g_focus.on) {
            uint32_t w = 0, h = 0;
            if (TexSize(res, w, h) && ((w == g_focus.gameW && h == g_focus.gameH) ||
                                       (w == g_focus.outerW && h == g_focus.outerH))) {
                g_eyeSeen = true;
                Log("Quad: outer L writes an eye target (%u x %u) in frame %llu: the device's D3D11 hooks go in at the "
                    "next frame", w, h, (unsigned long long)g_frameNo);
            }
        }
        if (!g_outLogged[g]) {
            g_outLogged[g] = true;
            Log("Quad: %s writes its final image into %s", kGroupNames[g], DescribeTex(res).c_str());
        }
        if (g == OuterL) TexSize(res, g_focus.outerOutW, g_focus.outerOutH);
        if (g_shotFrame) shots::Grab(gpu::Context(), res, g);
        // Diagnostics: every clone of focus as focus L left it.
        if (g_shotFrame && g == FocusL)
            for (int i = kShotFixed; i < g_shotCount; ++i) shots::Grab(gpu::Context(), g_dumpRes[i - kShotFixed], i);
        // Only after this frame's earlier groups (a stale task address otherwise); in outer-only mode nothing is composed.
        const unsigned upTo = (2u << g) - 1;
        if (g_focus.on && g_graph.ok && !g_frameSkip && (g_began & upTo) == upTo) {
            if (g == OuterR) CopyLocked(CopyOuterR, res);
            if (g == FocusL && (Cfg().quadCompose || !g_composer.draw)) CopyLocked(CopyFocusL, res);
        }
    });
    hookprof::SetGroup(-1);
    if (res) res->Release();
    if (fix.on) ReadFixation(fix);
    return r;
}

// ---------------------------------------------------------------- MVR forward step 1 (B9a)

void __fastcall NoFinish(void*) {}

// A leaf task's Execute without its Finish: Execute ends with `jmp [vtable+0x38]`, so for the call the task gets a copy
// of its vtable whose slot 7 returns. The executor still runs the task later, and the proxy then skips it (Finish
// only), so the group's scheduler sees it once. `fn`: the Execute to call (a detour's original), else vtable +0x48.
constexpr int kVtCopy = 16;
bool ExecuteOnly(uint8_t* task, Fn4 fn) {
    void** vt = *(void***)task;
    void* copy[kVtCopy];
    if (!hooks::TryRead(vt, copy, sizeof(copy))) return false;
    copy[kFinishSlot] = (void*)&NoFinish;
    bool ok = true;
    *(void***)task = copy;
    __try {
        if (fn)
            fn(task, nullptr, nullptr, nullptr);
        else
            ((ExecuteFn)vt[kExecuteSlot])(task);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    *(void***)task = vt;
    return ok;
}

// The engine's command buffer recording (Ghidra, 2026-11-07): a *BuildCommandThread task queues each recording through
// device+0x558 (a queue per worker at device+0xe1d0 + k * 0x30: u16 counters at +0x2 and +0xa, index mask at +0x24;
// k = 0 is the shared one) and releases its dependents at once (0xcde2e0, state 3), so the render thread goes on while
// workers 1..n-1 (n at device+0xf190) record. A worker takes a job by clearing its bit in device+0xe1c0 and sets it
// again when done; the command buffer (vtable 0x2111cb8) has +0x98 set while it records, and its replaying task waits
// for it (+0x60). Recordings read the engine objects' D3D11 views and sizes, so they must not run while the proxy has
// focus's clones in those objects: a recording of outer's then holds clone views (B9a run 3, mode 3 flickered).
constexpr size_t kDevWorkers = 0xf190, kDevIdle = 0xe1c0, kDevQueues = 0xe1d0, kDevQueueStride = 0x30;
constexpr size_t kQueueA = 0x2, kQueueB = 0xa, kQueueMask = 0x24;
constexpr size_t kCmdBufBusy = 0x98;
constexpr size_t kCtxBufFirst = 0x7e0, kCtxBufEnd = 0x8b8;  // the render context's command buffers (0x7d96f0)
constexpr double kWorkerWaitMs = 2.0;
uint8_t* g_testDevice = nullptr;  // TestFocusTasks: the engine's device and its command buffers' vtable
uintptr_t g_testBufVt = 0;

// True when no recording is queued or running; `why` gets the reason when the state cannot be read.
bool EngineIdle(uint8_t* ctx, const char** why) {
    uint8_t* dev = nullptr;
    uint32_t n = 0, idle = 0;
    if (g_testDevice)
        dev = g_testDevice;
    else if (!hooks::TryRead((void*)hooks::Address(Id::EngineDevice), &dev, 8))
        dev = nullptr;
    if (!dev || !hooks::TryRead(dev + kDevWorkers, &n, 4) || n < 1 || n > 32) {
        *why = "the engine's worker state is unreadable";
        return false;
    }
    for (uint32_t k = 0; k < n; ++k) {
        uint8_t* q = dev + kDevQueues + k * kDevQueueStride;
        uint16_t a = 0, b = 0;
        uint32_t mask = 0;
        if (!hooks::TryRead(q + kQueueA, &a, 2) || !hooks::TryRead(q + kQueueB, &b, 2) ||
            !hooks::TryRead(q + kQueueMask, &mask, 4)) {
            *why = "the engine's worker state is unreadable";
            return false;
        }
        if (((uint32_t)a - (uint32_t)b) & mask) return false;  // queued
    }
    // After the queues: a worker clears its bit before it takes a job, so with the queues empty a set bit means done.
    if (!hooks::TryRead(dev + kDevIdle, &idle, 4)) {
        *why = "the engine's worker state is unreadable";
        return false;
    }
    for (uint32_t k = 1; k < n; ++k)
        if (!(idle & (1u << k))) return false;  // worker k busy
    const uintptr_t vt = g_testDevice ? g_testBufVt : hooks::Address(Id::CmdBufVtable);
    for (size_t off = kCtxBufFirst; off < kCtxBufEnd; off += 8) {
        uint8_t* buf = nullptr;
        uintptr_t bvt = 0;
        uint8_t busy = 0;
        if (!hooks::TryRead(ctx + off, &buf, 8) || !buf || !hooks::TryRead(buf, &bvt, 8) || bvt != vt) continue;
        if (hooks::TryRead(buf + kCmdBufBusy, &busy, 1) && busy) return false;
    }
    return true;
}

// Waits up to kWorkerWaitMs for EngineIdle. False: still busy (or unreadable, `why`).
bool WaitEngineIdle(uint8_t* ctx, const char** why, double* waitedMs) {
    LARGE_INTEGER t0{}, t{};
    QueryPerformanceCounter(&t0);
    const int64_t limit = (int64_t)(kWorkerWaitMs * g_qpcFreq / 1000.0);
    for (unsigned i = 0;; ++i) {
        const char* w = nullptr;
        const bool idle = EngineIdle(ctx, &w);
        QueryPerformanceCounter(&t);
        *waitedMs = g_qpcFreq ? (t.QuadPart - t0.QuadPart) * 1000.0 / g_qpcFreq : 0;
        if (idle) return true;
        if (w) {
            *why = w;
            return false;
        }
        if (t.QuadPart - t0.QuadPart > limit) {
            *why = "the engine's workers still recording after 2 ms";
            return false;
        }
        if (i > 64)
            SwitchToThread();
        else
            YieldProcessor();
    }
}

// Render thread, inside RunTask right before outer's CPhase3Render (eye 0 only, mvr_pass.h): focus's view is swapped
// in as its CBeginEye detour does (without the focus culling: the G-buffer pass it culls is skipped), focus's clones go
// in, the stash goes into them, then the focus group's CBeginEye, CSSAORender and CPhase2Render run without Finish;
// afterwards outer's clones state, view and CBeginEye (view number, eye target, global slot 0x13) come back.
// `og`: the outer group running now, the eye's own or outer L's (for focus R when outer L's forward pass draws its view).
void EarlyFocus(int eye, int og) {
    if (!mvrpass::EarlyWanted(eye)) return;
    const int fg = FocusL + eye;
    uint8_t *fBegin = nullptr, *oBegin = nullptr, *ssao = nullptr, *phase2 = nullptr;
    const char* why = nullptr;
    Run run{};
    // No recording may run while focus's view and clones are in (above).
    {
        uint8_t* octx = nullptr;
        Safe("early focus (context)", [&] {
            std::lock_guard lock(g_m);
            if (g_graph.begin[og]) octx = *(uint8_t**)((uint8_t*)g_graph.begin[og] + g_taskCtx);
        });
        double waited = 0;
        if (!octx) why = "no eye groups";
        else if (!WaitEngineIdle(octx, &why, &waited)) {
            if (!why) why = "the engine's workers busy";
        }
        mvrpass::EarlyWaited(waited);
        if (why) {
            mvrpass::EarlyRefused(eye, why);
            return;
        }
    }
    Safe("early focus (swap)", [&] {
        std::lock_guard lock(g_m);
        fBegin = (uint8_t*)g_graph.begin[fg];
        oBegin = (uint8_t*)g_graph.begin[og];
        ssao = g_eyeTasks[fg].ssao;
        phase2 = g_eyeTasks[fg].phase2;
        if (!g_graph.ok || !fBegin || !oBegin) {
            why = "no eye groups";
            return;
        }
        if (!ssao || !phase2) {
            why = "the focus group has no single CSSAORender and CPhase2Render";
            return;
        }
        if (!(g_began & (1u << og)) || (g_began & (1u << fg))) {
            why = "outer's group not running or focus's already begun";
            return;
        }
        if (!g_focus.on || g_frameSkip) {
            why = "no focus window or outer only";
            return;
        }
        if (g_swap.ctx) {
            why = "a view swap is active";
            return;
        }
        if (!clones::IsReady(true)) {  // outer's clones may be in (B20 K3: corner layout, DLSS SR)
            why = "the clones are not ready";
            return;
        }
        uint8_t* ctx = *(uint8_t**)(fBegin + g_taskCtx);
        const int view = *(int*)(fBegin + g_taskView);
        if (!ctx || view != kFocusView || ctx != *(uint8_t**)(oBegin + g_taskCtx)) {
            why = "focus's CBeginEye has another context or view";
            return;
        }
        SwapInLocked(ctx, fg, kSourceView[fg], run, false, true);
        if (!run.projected) {
            RestoreLocked();
            why = "no focus projection";
        }
    });
    if (g_fault.load(std::memory_order_relaxed)) why = "proxy fault";
    if (why) {
        mvrpass::EarlyRefused(eye, why);
        return;
    }
    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    const gpu::Span span = eye ? gpu::EarlyR : gpu::EarlyL;
    gpu::SpanBegin(span);
    ID3D11DeviceContext* imm = gpu::Context();
    // Outer's set out (its clones in the corner layout, B20 K3; its scene clones with DLSS SR), focus's in (its clones,
    // its scene clones, or none at the game's size: the engine's textures); BeginGroup(Outer) below puts outer's back.
    clones::EndGroup(imm);
    const bool other = eye != og - OuterL;
    if (other) clones::SetFocusEye(eye);
    clones::BeginGroup(imm, clones::Focus);
    samplers::BeginFocusPart(false, imm);
    bool ran = false, ok = true;
    if (mvrpass::GetEarly() == 3) {  // diagnosis: the swap and both CBeginEye, no task moved
        ran = true;
        ok = ExecuteOnly(fBegin, o_beginExec);
    } else if (mvrpass::EarlyBegin(eye, run.projected)) {
        ran = true;
        ok = ExecuteOnly(fBegin, o_beginExec) && ExecuteOnly(ssao, nullptr) &&
             (mvrpass::GetEarly() != 1 || ExecuteOnly(phase2, nullptr));
    }
    samplers::EndFocusPart(imm);
    clones::EndGroup(imm);
    if (other) clones::SetFocusEye(og - OuterL);
    clones::BeginGroup(imm, clones::Outer);
    Guard("early focus (restore)", [&] {
        std::lock_guard lock(g_m);
        if (g_swap.ctx && g_swap.group == fg) RestoreLocked();
    });
    gpu::SpanEnd(span);
    if (!ran) return;
    ok &= ExecuteOnly(oBegin, o_beginExec);
    QueryPerformanceCounter(&t1);
    mvrpass::EarlyEnd(eye, g_qpcFreq ? (t1.QuadPart - t0.QuadPart) * 1000.0 / g_qpcFreq : 0, ok);
    if (!ok) {
        mvrpass::SetEarly(0);
        Log("Quad: MVR early SSAO and lights: ENGINE FAULT in an early task (frame %llu); the step is off",
            (unsigned long long)g_frameNo);
    }
}

// Outer R's SSAO and lights in outer L's group, right before its CPhase3Render, whose four views read them (mvr_pass.h). The
// tasks take the view number, its camera slot and targets from the context when they run (CBeginEye sets the number), so
// outer R's own CBeginEye before them and outer L's again after them is all the state they need: no view swap, both outers
// have one size. Outer R's own copies of the shared targets go in at the D3D11 calls (clones::SetRight).
void EarlyRight() {
    uint8_t *rBegin = nullptr, *lBegin = nullptr, *ssao = nullptr, *phase2 = nullptr, *ctx = nullptr;
    const char* why = nullptr;
    Safe("early lights of outer R", [&] {
        std::lock_guard lock(g_m);
        rBegin = (uint8_t*)g_graph.begin[OuterR];
        lBegin = (uint8_t*)g_graph.begin[OuterL];
        ssao = g_eyeTasks[OuterR].ssao;
        phase2 = g_eyeTasks[OuterR].phase2;
        if (!g_graph.ok || !rBegin || !lBegin) {
            why = "no eye groups";
            return;
        }
        ctx = *(uint8_t**)(rBegin + g_taskCtx);
        why = !ssao || !phase2 ? "outer R's group has no single CSSAORender and CPhase2Render"
              : !(g_began & (1u << OuterL)) || (g_began & (1u << OuterR)) ? "outer L's group not running or outer R's already begun"
              : g_swap.ctx                                                ? "a view swap is active"
              : !clones::IsReady(true)                                    ? "the clones are not ready"
              : !ctx || ctx != *(uint8_t**)(lBegin + g_taskCtx) || *(int*)(rBegin + g_taskView) != kSourceView[FocusR]
                  ? "outer R's CBeginEye has another context or view"
                  : nullptr;
    });
    if (g_fault.load(std::memory_order_relaxed)) why = "proxy fault";
    double waited = 0;  // a recording must not see outer R's view number
    if (!why && !WaitEngineIdle(ctx, &why, &waited) && !why) why = "the engine's workers busy";
    if (why) return mvrpass::RightLightsRefused(why);
    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    if (!mvrpass::RightLightsBegin()) return;
    gpu::SpanBegin(gpu::LitOuterR);
    bool ok = ExecuteOnly(rBegin, o_beginExec) && ExecuteOnly(ssao, nullptr) && ExecuteOnly(phase2, nullptr);
    gpu::SpanEnd(gpu::LitOuterR);
    ok &= ExecuteOnly(lBegin, o_beginExec);
    QueryPerformanceCounter(&t1);
    mvrpass::RightLightsEnd(g_qpcFreq ? (t1.QuadPart - t0.QuadPart) * 1000.0 / g_qpcFreq : 0, ok);
    if (!ok) {
        mvrpass::SetFourViews(mvrpass::GetFourViews() - 2);
        Log("Quad: MVR four views: ENGINE FAULT in outer R's early SSAO and lights (frame %llu); the forward pass of four views is off",
            (unsigned long long)g_frameNo);
    }
}

// Focus's live track map right before outer's CPhase1Render of the eye, so view 1 of outer's G-buffer and forward
// passes reads focus's own map (mvr_pass.h EarlyMapWanted). The game build's code:
//   - CLiveTrackBuildCommandThread::Execute (0xaf96b0): with the context (task+0x860) on (bytes 0 and 1), its two
//     command buffers (ctx+0x7d0, +0x7d8) and the live track manager's track (0xb0df10 returns 0x29e57c0, +0x268) it
//     calls 0xcde2e0 (state 3: releases the task's dependents) and 0xaf9710, which queues the two recordings
//     (device+0x558); else only its Finish;
//   - CLiveTrackRender::Execute (0xaf9a20) waits for each buffer (+0x60) and replays it, then Finish.
// So the early run calls 0xaf9710 alone (focus's group must not be released now) and the render's Execute without its
// Finish, with focus's view and targets in as for the early SSAO and lights (EarlyFocus); the focus group then skips
// both. Both tasks belong to focus's group, whose context is outer's (checked), so the buffers are free: outer's own
// CLiveTrackRender replayed them before its CPhase1Render.
using RecordFn = void(__fastcall*)(uint8_t*);
bool g_ltCodeChecked = false, g_ltCodeOk = false;

// The two tasks' Execute are the resolver's (otherwise the step stays off).
bool LiveTrackCodeOk(uint8_t* build, uint8_t* render) {
    if (g_ltCodeChecked) return g_ltCodeOk;
    g_ltCodeChecked = true;
    if (!hooks::Ready(Module::LiveTrack)) {
        Log("Quad: MVR live track early: off on this game build (%s; see the Resolve lines)",
            hooks::Lacks(Module::LiveTrack).c_str());
        return false;
    }
    const uintptr_t base = hooks::ExeBase();
    uintptr_t bvt = 0, rvt = 0, bex = 0, rex = 0;
    g_ltCodeOk = hooks::TryRead(build, &bvt, 8) && hooks::TryRead(render, &rvt, 8) &&
                 hooks::TryRead((void*)(bvt + kExecuteSlot * 8), &bex, 8) &&
                 hooks::TryRead((void*)(rvt + kExecuteSlot * 8), &rex, 8) && bex == hooks::Address(Id::LtBuildExecute) &&
                 rex == hooks::Address(Id::LtRenderExecute);
    Log("Quad: MVR live track early: %s (build Execute AMS2AVX.exe+0x%llX, render Execute +0x%llX)",
        g_ltCodeOk ? "the tasks' code matches" : "the tasks' code does NOT match this game build; the step is off",
        (unsigned long long)(bex ? bex - base : 0), (unsigned long long)(rex ? rex - base : 0));
    return g_ltCodeOk;
}

// What CLiveTrackBuildCommandThread::Execute checks before it records (false: it would only finish, nothing to draw).
bool LiveTrackRecords(uint8_t* build) {
    uint8_t* ctx = nullptr;
    uint8_t on[2] = {};
    uint64_t buf[2] = {}, track = 0;
    return hooks::TryRead(build + g_taskCtx, &ctx, 8) && ctx && hooks::TryRead(ctx, on, 2) && on[0] && on[1] &&
           hooks::TryRead(ctx + hooks::Value(Id::CtxLtBuffers), buf, 16) && buf[0] && buf[1] &&
           hooks::TryRead((void*)(hooks::Address(Id::LtManager) + hooks::Value(Id::LtManagerTrack)), &track, 8) &&
           track;
}

bool RecordOnly(uint8_t* build) {
    __try {
        ((RecordFn)hooks::Address(Id::LtBuildRecord))(build);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// `og`: the outer group running now, the eye's own or outer L's (for focus R when outer L's passes draw its view).
void EarlyMap(int eye, int og) {
    if (!mvrpass::EarlyMapWanted(eye)) return;
    const int fg = FocusL + eye;
    uint8_t *fBegin = nullptr, *oBegin = nullptr, *build = nullptr, *render = nullptr;
    const char* why = nullptr;
    Run run{};
    // No recording may run while focus's view and clones are in (EngineIdle). The ones the early run queues itself are
    // done when the render's replay returns (it waits for them).
    {
        uint8_t* octx = nullptr;
        Safe("early map (context)", [&] {
            std::lock_guard lock(g_m);
            if (g_graph.begin[og]) octx = *(uint8_t**)((uint8_t*)g_graph.begin[og] + g_taskCtx);
        });
        double waited = 0;
        if (!octx) why = "no eye groups";
        else if (!WaitEngineIdle(octx, &why, &waited)) {
            if (!why) why = "the engine's workers busy";
        }
        if (why) {
            mvrpass::EarlyMapRefused(eye, why);
            return;
        }
    }
    Safe("early map (swap)", [&] {
        std::lock_guard lock(g_m);
        fBegin = (uint8_t*)g_graph.begin[fg];
        oBegin = (uint8_t*)g_graph.begin[og];
        build = g_eyeTasks[fg].ltBuild;
        render = g_eyeTasks[fg].ltRender;
        if (!g_graph.ok || !fBegin || !oBegin) {
            why = "no eye groups";
            return;
        }
        if (!build || !render) {
            why = "the focus group has no single CLiveTrackBuildCommandThread and CLiveTrackRender";
            return;
        }
        if (!LiveTrackCodeOk(build, render)) {
            why = "the live track tasks' code does not match this game build";
            return;
        }
        if (!(g_began & (1u << og)) || (g_began & (1u << fg))) {
            why = "outer's group not running or focus's already begun";
            return;
        }
        if (!g_focus.on || g_frameSkip) {
            why = "no focus window or outer only";
            return;
        }
        if (g_swap.ctx) {
            why = "a view swap is active";
            return;
        }
        if (!clones::IsReady(true)) {
            why = "the clones are not ready";
            return;
        }
        uint8_t* ctx = *(uint8_t**)(fBegin + g_taskCtx);
        const int view = *(int*)(fBegin + g_taskView);
        uint8_t* bctx = nullptr;
        if (!ctx || view != kFocusView || ctx != *(uint8_t**)(oBegin + g_taskCtx) ||
            !hooks::TryRead(build + g_taskCtx, &bctx, 8) || bctx != ctx) {
            why = "focus's CBeginEye or live track build has another context or view";
            return;
        }
        if (!LiveTrackRecords(build)) {
            why = "the live track build would not record";
            return;
        }
        SwapInLocked(ctx, fg, kSourceView[fg], run, false, true);
        if (!run.projected) {
            RestoreLocked();
            why = "no focus projection";
        }
    });
    if (g_fault.load(std::memory_order_relaxed)) why = "proxy fault";
    if (why) {
        mvrpass::EarlyMapRefused(eye, why);
        return;
    }
    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    ID3D11DeviceContext* imm = gpu::Context();
    // Outer's set out, focus's in (its view-size clones, or the engine's textures at the game's size), as in EarlyFocus;
    // BeginGroup(Outer) below puts outer's back. With DLSS SR not the scene clones: view 1 reads the map by UV, and at
    // the render size the thin parts of its track mask come out of the upscale as white blocks.
    clones::EndGroup(imm);
    const bool other = eye != og - OuterL;
    if (other) clones::SetFocusEye(eye);
    clones::BeginGroup(imm, clones::Focus, true);
    samplers::BeginFocusPart(false, imm);
    const gpu::Span span = eye ? gpu::EarlyMapR : gpu::EarlyMapL;
    gpu::SpanBegin(span);
    bool ok = ExecuteOnly(fBegin, o_beginExec) && RecordOnly(build) && ExecuteOnly(render, nullptr);
    gpu::SpanEnd(span);
    samplers::EndFocusPart(imm);
    clones::EndGroup(imm);
    if (other) clones::SetFocusEye(og - OuterL);
    clones::BeginGroup(imm, clones::Outer);
    Guard("early map (restore)", [&] {
        std::lock_guard lock(g_m);
        if (g_swap.ctx && g_swap.group == fg) RestoreLocked();
    });
    ok &= ExecuteOnly(oBegin, o_beginExec);
    QueryPerformanceCounter(&t1);
    mvrpass::EarlyMapEnd(eye, g_qpcFreq ? (t1.QuadPart - t0.QuadPart) * 1000.0 / g_qpcFreq : 0, ok);
    if (!ok) {
        mvrpass::SetLiveTrackEarly(false);
        Log("Quad: MVR live track early: ENGINE FAULT in a moved task (frame %llu); the step is off",
            (unsigned long long)g_frameNo);
    }
}

// ---------------------------------------------------------------- D3D11 detour

using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                      ID3D11DepthStencilView*);
OMSetRenderTargetsFn o_omSetRt = nullptr;
constexpr int kSlotOMSetRenderTargets = 33;  // ID3D11DeviceContext vtable (d3d11.h order)

// Outer L's G-buffer bind (RGBA8, RGBA16 unorm and the linear depth, R32 float) at outer's size or larger: that depth
// as bound. The rear-view mirror's camera draws a G-buffer of its own (512 x 512) earlier in the group. The first
// watched frames' binds are described in the log.
void FixationTargets(UINT n, ID3D11RenderTargetView* const* rtv) {
    const bool describe = g_fixBindLogs < 64;
    char line[400];
    int len = 0;
    int r32 = -1, rgba16 = -1;
    UINT slice = 0;
    for (UINT i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (!rtv[i]) {
            if (describe && len < (int)sizeof line - 40) len += snprintf(line + len, sizeof line - len, " -");
            continue;
        }
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        rtv[i]->GetDesc(&d);
        if (describe && len < (int)sizeof line - 40)
            len += snprintf(line + len, sizeof line - len, " %d/%d%s", (int)d.Format, (int)d.ViewDimension,
                            d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? "a" : "");
        if (d.Format >= DXGI_FORMAT_R16G16B16A16_TYPELESS && d.Format <= DXGI_FORMAT_R16G16B16A16_SINT) rgba16 = (int)i;
        if (r32 < 0 && (d.Format == DXGI_FORMAT_R32_FLOAT || d.Format == DXGI_FORMAT_R32_TYPELESS) &&
            (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D || d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY)) {
            r32 = (int)i;
            slice = d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? d.Texture2DArray.FirstArraySlice : 0;
        }
    }
    bool hit = r32 >= 0 && rgba16 >= 0;
    ID3D11Texture2D* tex = nullptr;
    D3D11_TEXTURE2D_DESC td{};
    if (hit) {
        ID3D11Resource* res = nullptr;
        rtv[r32]->GetResource(&res);
        if (res) {
            res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex);
            res->Release();
        }
        if (tex) tex->GetDesc(&td);
        hit = tex && td.Width >= g_fixMinW && td.Height >= g_fixMinH;
        if (describe && len < (int)sizeof line - 40)
            len += snprintf(line + len, sizeof line - len, ", the R32 %ux%u", td.Width, td.Height);
    }
    if (describe) {
        ++g_fixBindLogs;
        Log("Quad: convergence: outer L binds %u targets (format/dimension):%s (thread %lu, the group's %lu)%s", n,
            len ? line : "", GetCurrentThreadId(), (unsigned long)g_fixBeginTid,
            hit ? ": the G-buffer, its linear depth taken" : "");
    }
    if (!hit) {
        if (tex) tex->Release();
        return;
    }
    std::lock_guard lock(g_fixM);
    if (g_fixTex) g_fixTex->Release();
    g_fixTex = tex;
    g_fixSlice = slice;
    g_fixWatch = false;
}

// Inside CEndEye::Execute the game first binds the eye's Submit texture and copies the view's final image into it
// (0xdb7ab0), then draws the desktop mirror (3440 x 1440 in the first M4.2 run), so only the first bind counts.
void STDMETHODCALLTYPE D_OMSetRenderTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv,
                                            ID3D11DepthStencilView* dsv) {
    hookprof::Scope prof(hookprof::KTargets);
    void* caller = _ReturnAddress();
    // An entry's device that is only watched (WatchEyeOutputs): CEndEye's target, nothing else changes.
    if (!gpu::Context()) {
        if (t_inEndEye && !t_endRes && n && rtv && rtv[0] && c == g_watchCtx) rtv[0]->GetResource(&t_endRes);
        hookprof::Orig o;
        o_omSetRt(c, n, rtv, dsv);
        return;
    }
    // Clones' bind fix: a pass with its own views of a cloned target binds the clone.
    ID3D11RenderTargetView* trtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ID3D11DepthStencilView* tdsv = nullptr;
    if (clones::MapTargets(c, n, rtv, dsv, trtv, &tdsv, caller)) {
        rtv = trtv;
        dsv = tdsv;
    }
    // MVR gate B8: outer's G-buffer pass binds two-slice copies.
    ID3D11RenderTargetView* mrtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ID3D11DepthStencilView* mdsv = nullptr;
    if (n <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && mvrpass::MapTargets(c, n, rtv, dsv, mrtv, &mdsv)) {
        rtv = mrtv;
        dsv = mdsv;
    }
    if (t_inEndEye && !t_endRes && n && rtv && rtv[0] && c == gpu::Context())
        rtv[0]->GetResource(&t_endRes);
    {
        hookprof::Orig o;
        o_omSetRt(c, n, rtv, dsv);
    }
    if (g_fixWatch.load(std::memory_order_relaxed) && n && rtv && c == gpu::Context()) FixationTargets(n, rtv);
    clones::OnOMSetRenderTargets(c, n, rtv, dsv, caller);
    sunfx::OnSetTargets(c, n, rtv);
    taaviews::OnSetTargets(c, n, rtv);
}

void LogStatsLocked(const Stats& s, const char* what) {
    double f = s.full ? (double)s.full : 1;
    Log("Quad stats%s: %llu in-game frames, %llu with all four eye groups, %llu partial; focus L swaps %llu (with VR eye "
        "data %llu), frames with the focus projection %llu, late restores %llu, frames with outputs other than the "
        "Submit textures %llu; %s L/R %llu/%llu, outer only L/R %llu/%llu, right game texture %llu; "
        "outer-only frames %llu (focus group leaks %llu, tasks skipped so far %llu); CPU per group (CBeginEye to "
        "CEndEye, full frames): outer L %.2f ms, outer R %.2f ms, focus L %.2f ms, focus R %.2f ms",
        what, (unsigned long long)s.frames, (unsigned long long)s.full, (unsigned long long)s.partial,
        (unsigned long long)s.swaps, (unsigned long long)s.eyeSwaps, (unsigned long long)s.projected,
        (unsigned long long)s.lateRestores, (unsigned long long)s.outNotSubmit,
        g_composer.draw ? "Submit composed" : "views handed", (unsigned long long)s.composed[0],
        (unsigned long long)s.composed[1], (unsigned long long)s.outerOnly[0], (unsigned long long)s.outerOnly[1],
        (unsigned long long)s.rightAsIs, (unsigned long long)s.outerFrames, (unsigned long long)s.skipLeaks,
        (unsigned long long)g_skipped.load(), s.cpuMs[0] / f, s.cpuMs[1] / f, s.cpuMs[2] / f, s.cpuMs[3] / f);
    if (g_mirrors.skipped || (g_mirrors.On() && g_mirrors.kept) || (g_mirrors.On() && !g_mirrorsFound)) {
        Log("Quad mirrors: drawn in %llu frames, kept their last image in %llu (mirrors_every %d%s)",
            (unsigned long long)g_mirrors.kept, (unsigned long long)g_mirrors.skipped, g_mirrors.Every(),
            g_mirrorsFound ? "" : "; NOT AVAILABLE: this frame graph has other mirror tasks");
        g_mirrors.kept = g_mirrors.skipped = 0;
    }
    const uint64_t emKept = g_envmap.kept.exchange(0, std::memory_order_relaxed);
    const uint64_t emSkip = g_envmap.skipped.exchange(0, std::memory_order_relaxed);
    if (emSkip || (g_envmap.On() && emKept) || (g_envmap.On() && !g_envmapFound)) {
        Log("Quad envmap: drawn in %llu frames, kept their last image in %llu (envmap_every %d%s)",
            (unsigned long long)emKept, (unsigned long long)emSkip, g_envmap.Every(),
            g_envmapFound ? "" : "; NOT AVAILABLE: this frame graph has other envmap tasks");
    }
    const uint64_t* n = s.bySource;
    const double all = (double)std::max<uint64_t>(1, n[0] + n[1] + n[2] + n[3]);
    Log("Quad focus window%s: frames on the live gaze %llu (%.1f%%), held gaze %llu (%.1f%%), fixed center %llu "
        "(%.1f%%), frozen gaze %llu (%.1f%%); gaze lost for longer than gaze_hold_s %llu times",
        what, (unsigned long long)n[SrcLive], 100 * n[SrcLive] / all, (unsigned long long)n[SrcHeld],
        100 * n[SrcHeld] / all, (unsigned long long)n[SrcFixed], 100 * n[SrcFixed] / all,
        (unsigned long long)n[SrcFrozen], 100 * n[SrcFrozen] / all, (unsigned long long)s.gazeLost);
    const double c = s.cullFrames ? (double)s.cullFrames : 1;
    Log("Quad focus culling%s: %s; frames culled %llu of %llu with it on; per focus group on the render thread (inside "
        "its CPU above) L %.3f ms, R %.3f ms; renderables eye %.0f -> focus L %.0f, R %.0f; draw queue eye %.0f -> "
        "focus L %.0f, R %.0f",
        what, g_cullFault ? "STOPPED after an engine fault" : g_cull.failed ? "OFF after failed checks" :
              g_cullOn ? "on" : "off", (unsigned long long)s.cullFrames, (unsigned long long)s.cullOnFrames,
        s.cullMs[0] / c, s.cullMs[1] / c, s.setEye / c, s.setFocus[0] / c, s.setFocus[1] / c, s.queueEye / c,
        s.queueFocus[0] / c, s.queueFocus[1] / c);
    if (g_emptyQueue || s.eqEmptied[0] || s.eqEmptied[1] || s.eqOwn[0] || s.eqOwn[1]) {
        Log("Quad empty focus queue%s (O2 step 2, mvr_empty_queue %s): focus groups emptied before "
            "CForwardBuildCommandThread L %llu / R %llu (entries %.0f / %.0f per group), kept their queue L %llu / R "
            "%llu (latest reason: %s), refilled before CEndEye %llu; the whole queue back before "
            "CPostForwardBlurBuildCommandThread L %llu / R %llu (waited %.3f / %.3f ms per group), only at CEndEye %llu (latest "
            "reason: %s)",
            what, g_emptyQueue ? "on" : "off", (unsigned long long)s.eqEmptied[0], (unsigned long long)s.eqEmptied[1],
            s.eqEntries[0] / (double)std::max<uint64_t>(1, s.eqEmptied[0]),
            s.eqEntries[1] / (double)std::max<uint64_t>(1, s.eqEmptied[1]), (unsigned long long)s.eqOwn[0],
            (unsigned long long)s.eqOwn[1], *g_eqWhy ? g_eqWhy : "none", (unsigned long long)s.eqRefilled,
            (unsigned long long)s.eqBack[0], (unsigned long long)s.eqBack[1],
            s.eqWaitMs[0] / (double)std::max<uint64_t>(1, s.eqEmptied[0]),
            s.eqWaitMs[1] / (double)std::max<uint64_t>(1, s.eqEmptied[1]), (unsigned long long)s.eqLate,
            *g_eqLateWhy ? g_eqLateWhy : "none");
    }
    if (g_vrOn || s.vrArmed[0] || s.vrArmed[1]) {
        const double armed = (double)std::max<uint64_t>(1, s.vrArmed[0] + s.vrArmed[1]);
        Log("Quad focus forward recording%s (O2 step 3, mvr_velocity_record_skip %s%s): armed L %llu / R %llu, "
            "recordings seen L %llu / R %llu, velocity submits skipped per group L %.0f / R %.0f (kept %.1f), own "
            "velocity sub-passes L %llu / R %llu (latest reason: %s), armed without outer's vectors %llu (stops %u of %u)",
            what, g_vrOn ? "on" : "off", g_vrStopped ? ", STOPPED" : "", (unsigned long long)s.vrArmed[0],
            (unsigned long long)s.vrArmed[1], (unsigned long long)s.vrSeen[0], (unsigned long long)s.vrSeen[1],
            s.vrSkipped[0] / (double)std::max<uint64_t>(1, s.vrArmed[0]),
            s.vrSkipped[1] / (double)std::max<uint64_t>(1, s.vrArmed[1]), s.vrKept / armed,
            (unsigned long long)s.vrOwn[0], (unsigned long long)s.vrOwn[1], *g_vrWhy ? g_vrWhy : "none",
            (unsigned long long)s.vrNoFill, g_vrStops, kVrMaxStops);
    }
}

void AddStats(Stats& a, const Stats& b) {
    a.frames += b.frames;
    a.full += b.full;
    a.partial += b.partial;
    a.swaps += b.swaps;
    a.eyeSwaps += b.eyeSwaps;
    a.lateRestores += b.lateRestores;
    a.outNotSubmit += b.outNotSubmit;
    a.projected += b.projected;
    for (int e = 0; e < 2; ++e) {
        a.composed[e] += b.composed[e];
        a.outerOnly[e] += b.outerOnly[e];
    }
    a.rightAsIs += b.rightAsIs;
    a.outerFrames += b.outerFrames;
    a.skipLeaks += b.skipLeaks;
    for (int s = 0; s < 4; ++s) a.bySource[s] += b.bySource[s];
    a.gazeLost += b.gazeLost;
    for (int g = 0; g < kGroups; ++g) a.cpuMs[g] += b.cpuMs[g];
    a.cullFrames += b.cullFrames;
    a.cullOnFrames += b.cullOnFrames;
    a.setEye += b.setEye;
    a.queueEye += b.queueEye;
    for (int i = 0; i < 2; ++i) {
        a.cullMs[i] += b.cullMs[i];
        a.setFocus[i] += b.setFocus[i];
        a.queueFocus[i] += b.queueFocus[i];
        a.eqEmptied[i] += b.eqEmptied[i];
        a.eqBack[i] += b.eqBack[i];
        a.eqWaitMs[i] += b.eqWaitMs[i];
        a.eqEntries[i] += b.eqEntries[i];
        a.eqOwn[i] += b.eqOwn[i];
    }
    a.eqRefilled += b.eqRefilled;
    a.eqLate += b.eqLate;
    for (int i = 0; i < 2; ++i) {
        a.vrArmed[i] += b.vrArmed[i];
        a.vrSeen[i] += b.vrSeen[i];
        a.vrSkipped[i] += b.vrSkipped[i];
        a.vrOwn[i] += b.vrOwn[i];
    }
    a.vrKept += b.vrKept;
    a.vrNoFill += b.vrNoFill;
}

// Shot rectangles for the focus window of both eyes. Outer views cover the whole grid at the size outer L rendered at in
// the latest frame (outer's own with clones, else the game's), so the window in them is (x0, y0, focusW, focusH) *
// scale; the composed eye is the grid (focus in its window).
void ShotRectsLocked(const focus::Eye* eye) {
    const focus::Geometry& g = g_focus.geo;
    const uint32_t ow = g_focus.outerOutW ? g_focus.outerOutW : g_focus.gameW;
    const uint32_t oh = g_focus.outerOutH ? g_focus.outerOutH : g_focus.gameH;
    const double sx = ow / (double)g.gridW, sy = oh / (double)g.gridH;
    for (int i = 0; i < 2; ++i) {
        const focus::Eye& e = eye[i];
        shots::Pair& p = g_shotPairs[i];
        p.rx = (float)(e.x0 * sx);
        p.ry = (float)(e.y0 * sy);
        p.rw = (float)(g.focusW * sx);
        p.rh = (float)(g.focusH * sy);
        shots::Pair& f = g_shotPairs[3 + i];
        f.rx = (float)e.x0;
        f.ry = (float)e.y0;
        f.rw = (float)g.focusW;
        f.rh = (float)g.focusH;
        f.inset = SharpInsetLocked();
        shots::Pair& o = g_shotPairs[5 + i];
        o.rw = (float)g.gridW;
        o.rh = (float)g.gridH;
    }
}

uint32_t SizePx(double v) { return (uint32_t)std::clamp(std::lround(v), 16L, 16384L); }

// DLSS SR (S2): the scene phase of each view at its render scale of the view's size. At the start, and at a frame start
// after the scales changed in qvfr.ini (a DLSS mode picked while the game runs).
uint32_t g_srSizes[4] = {};
uint32_t g_srAsked[8] = {};  // the sizes at the scales asked for (before AvoidAmbiguous) and the view sizes
int g_srScaleSwitch[2] = {-1, -1};  // benchmark sequence: outer's and focus's scale in percent over the ini's; -1 = not set
float SrScale(int which, float ini) {
    return g_srScaleSwitch[which] > 0 ? std::clamp(g_srScaleSwitch[which], 33, 100) / 100.0f : ini;
}
float OuterScaleNow() { return SrScale(0, Cfg().dlaaOuterRenderScale); }
float FocusScaleNow() { return SrScale(1, Cfg().dlaaFocusRenderScale); }
void ApplySrScalesLocked() {
    const float so = OuterScaleNow(), sf = FocusScaleNow();
    const uint32_t vw[2] = {g_focus.outerW, g_focus.focusTexW}, vh[2] = {g_focus.outerH, g_focus.focusTexH};
    const uint32_t asked[8] = {SizePx(vw[0] * (double)so), SizePx(vh[0] * (double)so),
                               SizePx(vw[1] * (double)sf), SizePx(vh[1] * (double)sf), vw[0], vh[0], vw[1], vh[1]};
    if (std::equal(asked, asked + 8, g_srAsked) && g_srSizes[0]) return;
    std::copy(asked, asked + 8, g_srAsked);
    // The constants fix after TAA (sr_cb.h) tells render-size values from view-size ones by value alone.
    uint32_t r[4];
    std::copy(asked, asked + 4, r);
    for (int k = 0; k < 2; ++k)
        if (srcb::AvoidAmbiguous(r[k * 2], r[k * 2 + 1], vw[k], vh[k]))
            Log("Quad: DLSS SR: %s's scene at %u x %u in place of %u x %u: at the scale asked for, size constants of the "
                "passes after TAA would be taken for the render size",
                k ? "focus" : "outer", r[k * 2], r[k * 2 + 1], asked[k * 2], asked[k * 2 + 1]);
    if (std::equal(r, r + 4, g_srSizes)) return;
    const bool live = g_srSizes[0] != 0;
    std::copy(r, r + 4, g_srSizes);
    clones::SetSceneSizes(r[0], r[1], r[2], r[3]);
    mvrpass::SetSceneSizes(r[0], r[1], r[2], r[3]);
    if (live) dlaa::OnSrScalesChanged(sf, so);
    Log("Quad: DLSS SR%s: outer's scene at %u x %u -> %u x %u, focus's at %u x %u -> %u x %u", live ? " (changed live)" : "",
        r[0], r[1], g_focus.outerW, g_focus.outerH, r[2], r[3], g_focus.focusTexW, g_focus.focusTexH);
}

// Frame start of a game started with mode=dlaa: the first render scale below 1 turns SR on. Only while DLSS computes the
// views: without it the scene phase would never end at a TAA resolve and nothing would scale it up.
void TurnSrOnLocked() {
#ifdef QVFR_HAVE_DLSS
    if (g_srOn || !g_patched || !g_d3dHooked || !g_focus.engaged || !Cfg().dlaa) return;
    if (!Upscales(OuterScaleNow(), FocusScaleNow()) || !dlaa::EvaluatesNow()) return;
    ID3D11DeviceContext* imm = gpu::Context();
    if (!imm) return;
    g_srOn = true;
    Log("Quad: DLSS SR turned on while the game runs: outer_render_scale %.3f, focus_render_scale %.3f; the clones watch "
        "the eye groups again (DLAA at the view sizes until they are ready)",
        OuterScaleNow(), FocusScaleNow());
    clones::SetSr(true);
    dlaa::TurnSrOn(FocusScaleNow(), OuterScaleNow());
    srcb::Install(imm, !mvrpass::InstancedDrawHooks());
    srprobe::Install(imm);
#endif
}

// First size query of a VR session: the focus window. Only with the engine hooks and the builder patch in place, so a
// game without focus groups keeps its full size. `given`: the sizes from the entry, else from the settings.
void SetupLocked(const ReadViews& read, const Sizes* given = nullptr) {
    if (g_focus.setupDone) return;
    g_focus.setupDone = true;
    static const char* const plain[2] = {"focus L vs outer L", "focus R vs outer R"};
    for (int i = 0; i < 2; ++i) g_shotPairs[i] = {g_shotPairs[i].a, g_shotPairs[i].b, plain[i]};
    for (size_t i = 3; i < std::size(g_shotPairs); ++i) {
        shots::Pair& p = g_shotPairs[i];
        p = {p.a, p.b, p.label};
    }
    if (!g_installed || !g_patched || !read) return;
    const Config& c = Cfg();
    focus::Geometry& g = g_focus.geo;
    // The window area of this session: the DFR section when it starts following the gaze, else the FFR one.
    g_focus.dfr = g_follow;
    const float secX = g_focus.dfr ? c.focusSectionX : c.fixedSectionX;
    const float secY = g_focus.dfr ? c.focusSectionY : c.fixedSectionY;
    focus::Views views;
    if (!read(views) || !focus::Compute(views, secX, secY, 0, 0, "Quad", g)) {
        Log("Quad: no focus window (see the line above); the game keeps the SteamVR size, the focus groups render the "
            "eye views");
        return;
    }
    if (given) {
        // The entry's runtime offers the game its size: the larger of outer and focus may differ per axis from it.
        g_focus.outerW = SizePx(given->outerW);
        g_focus.outerH = SizePx(given->outerH);
        g_focus.focusTexW = SizePx(given->focusW);
        g_focus.focusTexH = SizePx(given->focusH);
        g_focus.gameW = SizePx(given->gameW);
        g_focus.gameH = SizePx(given->gameH);
    } else {
        // Texture sizes as in mbucchia: multiplier x SteamVR size (focus: x section too). The game renders all four
        // views at its one size, so it gets the larger per axis.
        g_focus.outerW = SizePx(c.peripheralMultiplier * g.gridW);
        g_focus.outerH = SizePx(c.peripheralMultiplier * g.gridH);
        g_focus.focusTexW = SizePx((double)c.focusMultiplier * secX * g.gridW);
        g_focus.focusTexH = SizePx((double)c.focusMultiplier * secY * g.gridH);
        g_focus.gameW = std::max(g_focus.outerW, g_focus.focusTexW);
        g_focus.gameH = std::max(g_focus.outerH, g_focus.focusTexH);
    }
    g_focus.on = true;
    clones::SetSizes(g_focus.gameW, g_focus.gameH, g_focus.outerW, g_focus.outerH, g_focus.focusTexW,
                     g_focus.focusTexH);
    mvrpass::SetSizes(g_focus.gameW, g_focus.gameH, g_focus.outerW, g_focus.outerH, g_focus.focusTexW,
                      g_focus.focusTexH);
    if (g_srOn) ApplySrScalesLocked();
    g_focus.engaged = true;
    for (int i = 0; i < 2; ++i) {
        float cx = 0, cy = 0;
        WindowCenter(g.eye[i], i, nullptr, cx, cy);
        focus::Place(g, g.eye[i], cx, cy);
    }
    if (given)
        Log("Quad: native eye size (1:1 grid) %u x %u; sizes from the entry: outer %u x %u, focus window %u x %u grid "
            "pixels (%s section %.3f x %.3f) at %u x %u, the game's %u x %u",
            g.gridW, g.gridH, g_focus.outerW, g_focus.outerH, g.focusW, g.focusH, g_focus.dfr ? "DFR" : "FFR", secX,
            secY, g_focus.focusTexW, g_focus.focusTexH, g_focus.gameW, g_focus.gameH);
    else
        Log("Quad: SteamVR size (1:1 grid) %u x %u; outer wants %u x %u (peripheral_multiplier %.3f); focus window %u x "
            "%u grid pixels (%s section %.3f x %.3f) wants %u x %u (focus_multiplier %.3f); size returned to the game %u "
            "x %u",
            g.gridW, g.gridH, g_focus.outerW, g_focus.outerH, c.peripheralMultiplier, g.focusW, g.focusH,
            g_focus.dfr ? "DFR" : "FFR", secX, secY, g_focus.focusTexW, g_focus.focusTexH, c.focusMultiplier,
            g_focus.gameW, g_focus.gameH);
    const bool outerOwn = g_focus.outerW != g_focus.gameW || g_focus.outerH != g_focus.gameH;
    const bool focusOwn = g_focus.focusTexW != g_focus.gameW || g_focus.focusTexH != g_focus.gameH;
    Log("Quad: smaller targets (M7.4): %s; with clones the density of 1:1 is %.0f%% x %.0f%% for outer and "
        "%.0f%% x %.0f%% for focus, without them (clones off or failed) %.0f%% x %.0f%% and %.0f%% x %.0f%%",
        outerOwn && focusOwn ? "outer and focus render into clones in their own sizes"
        : outerOwn           ? "outer renders into clones in its own size, focus at the game size"
        : focusOwn           ? "focus renders into clones in its own size, outer at the game size"
                             : "outer and focus both want the game size",
        100.0 * g_focus.outerW / g.gridW, 100.0 * g_focus.outerH / g.gridH, 100.0 * g_focus.focusTexW / g.focusW,
        100.0 * g_focus.focusTexH / g.focusH, 100.0 * g_focus.gameW / g.gridW, 100.0 * g_focus.gameH / g.gridH,
        100.0 * g_focus.gameW / g.focusW, 100.0 * g_focus.gameH / g.focusH);
    static const char* const labels[2] = {"focus L vs its window in outer L", "focus R vs its window in outer R"};
    for (int i = 0; i < 2; ++i) {
        const focus::Eye& e = g.eye[i];
        Log("Quad: %s eye: full l %.5f r %.5f t %.5f b %.5f; fixed focus (FFR) l %.5f r %.5f t %.5f b %.5f at grid "
            "pixel (%u, %u)",
            i ? "right" : "left", e.l, e.r, e.t, e.b, e.fl, e.fr, e.ft, e.fb, e.x0, e.y0);
        g_shotPairs[i].label = labels[i];
        g_window.eye[i] = e;
    }
    ShotRectsLocked(g.eye);
    g_window.frame = 0;
    g_window.src = SrcFixed;
    Log("Quad: focus window %s at start (follow_gaze=%d, gaze_hold_s=%.2f; hotkey 0x%X+0x%X switches)",
        g_follow ? "follows the gaze (DFR)" : "fixed at the center (FFR)", c.followGaze, c.gazeHoldS, c.gazeKeyMod,
        c.gazeKey);
    if (c.quadCompose) {
        // With clones the focus texture has its own size (focus_multiplier x window), else the game size.
        const bool exact = g_focus.focusTexW == g.focusW && g_focus.focusTexH == g.focusH;
        const char* how = exact ? "pixel for pixel" : "bilinearly";
        if (c.legacyEdge) {
            const int band = c.quadMarginPx + c.quadFeatherPx;
            Log("Quad: composition on: each eye goes to SteamVR as a %u x %u image, outer scaled bilinearly, focus %s "
                "with margin %d px and the pre-M7 feather %d px (%u x %u shown fully sharp)",
                g.gridW, g.gridH, how, c.quadMarginPx, c.quadFeatherPx, g.focusW > 2u * band ? g.focusW - 2 * band : 0u,
                g.focusH > 2u * band ? g.focusH - 2 * band : 0u);
            if (2u * band >= std::min(g.focusW, g.focusH))
                Log("Quad: WARNING: margin_px + feather_px = %d is half the focus size or more; the focus never shows "
                    "fully", band);
        } else {
            const double shownW = (double)g.focusW - 2.0 * c.quadMarginPx, shownH = (double)g.focusH - 2.0 * c.quadMarginPx;
            Log("Quad: composition on: each eye goes to SteamVR as a %u x %u image, outer scaled bilinearly, focus %s "
                "with margin %d px and smoothen_focus_view_edges %.3f (%.0f x %.0f shown, %.0f x %.0f fully sharp)",
                g.gridW, g.gridH, how, c.quadMarginPx, c.smoothen, std::max(0.0, shownW), std::max(0.0, shownH),
                std::max(0.0, shownW * (1 - 2 * c.smoothen)), std::max(0.0, shownH * (1 - 2 * c.smoothen)));
            if (shownW <= 0 || shownH <= 0)
                Log("Quad: WARNING: margin_px = %d is half the focus window or more; the focus never shows",
                    c.quadMarginPx);
        }
    } else if (!g_composer.draw) {
        Log("Quad: the entry's runtime composes the four views (TakeViews)");
    } else {
        Log("Quad: composition off (compose=0): SteamVR gets outer at the game's render size");
    }
}

}  // namespace

InstallResult Install(const Composer& composer) {
    g_composer = composer;
    InstallResult res;
    if (Cfg().quadMode != QuadMode::Quad || !Cfg().wrap) {
        res.why = "quad views are off in the settings";
        return res;
    }
    if (!hooks::Init()) {
        res.why = "the hooking library did not start";
        return res;
    }
    static bool first = true;
    if (!first) {
        if (!g_installed) {
            res.why = "the engine hooks did not go in at the first start";
            return res;
        }
        hooks::EnableAll();
        if (!g_patched) Guard("Install (again)", [&] { g_patched = WritePatch(true); });
        g_on = true;
        res.on = g_patched;
        if (!res.on) res.why = "the builder patch could not be written";
        return res;
    }
    first = false;
    if (!hooks::Ready(Module::Core)) {
        res.why = hooks::Lacks(Module::Core);
        Log("Quad: off on this game build (%s; see the Resolve lines); no engine hooks, the game renders stereo as "
            "usual",
            res.why.c_str());
        return res;
    }
    g_taskCtx = hooks::Value(Id::TaskCtx);
    g_taskView = hooks::Value(Id::TaskView);
    g_ctxSlots = hooks::Value(Id::CtxSlots);
    g_appType = hooks::Value(Id::AppMode);
    g_appVr = hooks::Value(Id::AppVrDevice);
    g_vrEyeData = hooks::Value(Id::EyeDataBase);
    g_vrEyeSize = hooks::Value(Id::EyeDataStride);
    if (g_vrEyeSize < kEyeProj + kMatSize || g_vrEyeSize > kVrEyeMax) {
        Log("ERROR: Quad: VR device eye data stride 0x%zX is outside 0x%zX..0x%zX; no engine hooks, the game renders "
            "stereo as usual",
            g_vrEyeSize, kEyeProj + kMatSize, kVrEyeMax);
        res.why = "the VR device's eye data stride is out of range";
        return res;
    }
    Guard("Install", [&] {
        bool ok = true;
        ok &= hooks::Create(Id::BuilderOculusRift, (void*)D_Builder, (void**)&o_builder);
        ok &= hooks::Create(Id::BeginEyeCtor, (void*)D_BeginCtor, (void**)&o_beginCtor);
        ok &= hooks::Create(Id::EndEyeCtor, (void*)D_EndCtor, (void**)&o_endCtor);
        ok &= hooks::Create(Id::BonnetReflectionCtor, (void*)D_BonnetCtor, (void**)&o_bonnetCtor);
        ok &= hooks::Create(Id::BeginEyeExecute, (void*)D_BeginExec, (void**)&o_beginExec);
        ok &= hooks::Create(Id::EndEyeExecute, (void*)D_EndExec, (void**)&o_endExec);
        if (!ok) {
            // Without the ctor hooks the patched loop would hand views 3 and 4 to the engine.
            hooks::DisableAll();
            Log("Quad: engine hooks INCOMPLETE; no builder patch, the game renders stereo");
            return;
        }
        g_installed = true;
        Log("Quad: engine hooks installed (builder, eye task ctors, CBeginEye/CEndEye Execute)");
        g_app = (uint8_t*)hooks::Address(Id::AppObject);
        Log("Quad: app object at AMS2AVX.exe+0x%llX (VR device eye data swapped with the view 2 fields)",
            (unsigned long long)((uintptr_t)g_app - hooks::ExeBase()));
        g_patched = WritePatch(true);
        // Clones (M7.3): the factory hooks must be in place before the engine creates its render target pool.
        if (g_patched) clones::InstallEngineHooks();
        // DLSS SR (dlaa-plan S2): each group's scene phase in its kind's scene set at the render size.
        if (g_patched && SrAtStart()) {
            g_srOn = true;
            clones::SetSr(true);
            Log("Quad: DLSS SR: the scene renders at outer_render_scale %.3f of outer's size and focus_render_scale "
                "%.3f of focus's, DLSS scales it to the view size at the TAA resolve",
                Cfg().dlaaOuterRenderScale, Cfg().dlaaFocusRenderScale);
        }
        // Sun effects: the shader creation hook must be in place before the game makes its effect shaders.
        if (g_patched) sunfx::Install();
        // The shader patches serve only the MVR passes, which need their engine values.
        const bool mvrReady = hooks::Ready(Module::Mvr);
        if (g_patched && !mvrReady && (Cfg().mvrVsPatch || Cfg().mvrPsPatch || Cfg().mvrGbuffer))
            Log("MVR: off on this game build (%s; see the Resolve lines)", hooks::Lacks(Module::Mvr).c_str());
        // MVR gate B6: the vertex shader hook must be in place before the game makes its scene shaders.
        const bool mvrVs = g_patched && mvrReady && Cfg().mvrVsPatch && mvrvs::Install();
        // MVR gate B9b: the pixel shader patch runs in the sun effects hook and needs NVAPI from mvr_vs.
        if (g_patched && mvrReady && Cfg().mvrPsPatch) {
            if (mvrVs)
                mvrps::Install();
            else
                Log("MVR PS patch: off (needs [debug] mvr_vs_patch=1)");
        }
        // TAA views: the target helper hook must be in place before the game makes its TAA (track load).
        if (g_patched) {
            taaviews::SetJitterSource(&dlaa::FrameJitter);
            taaviews::Install();
        }
        // Quad <-> outer only needs the focus tasks from the builder's "add task" calls and the executor patch.
        const bool watchdog = hooks::Ready(Module::Watchdog);
        if (g_patched && watchdog && hooks::Create(Id::TaskGroupAddTask, (void*)D_AddTask, (void**)&o_addTask))
            g_execPatched = PatchExecutor();
        if (g_execPatched) StartStallWatch();
        else if (g_patched && !watchdog)
            Log("Quad: no quad <-> outer only switch on this game build (%s; see the Resolve lines)",
                hooks::Lacks(Module::Watchdog).c_str());
        else if (g_patched)
            Log("Quad: no add-task hook; no quad <-> outer only switch");
        // MVR gate B8: needs the patched VS (mvr_vs) and the executor thunk (it skips the focus groups' pass).
        // S2.2: with DLSS SR the G-buffer pass runs at the scene sets' render sizes (mvrpass::SetSceneSizes).
        if (Cfg().mvrGbuffer && g_execPatched && Cfg().mvrVsPatch && mvrReady) {
            mvrpass::SetJitterSource(&dlaa::FrameJitter);
            mvrpass::Install();
            fwdrec::Install();  // O2 step 3 (mvr_velocity_record_skip); logs it
            g_mvrEarlyCfg = Cfg().mvrEarly;  // Install took the setting
            g_mvrForwardCfg = Cfg().mvrForward;
            g_mvrFwdDepthCfg = Cfg().mvrForwardDepth;
            g_mvrVelocityCfg = Cfg().mvrVelocity;
            mvrmotion::SetEnabled(Cfg().mvrVelocity);
            mvrmotion::SetWindowSource(&MotionWindows);
            g_mvrVelSkipCfg = Cfg().mvrVelocitySkip;  // Install took the setting
            g_mvrGbufPsCfg = Cfg().mvrGbufferPs;
            g_mvrDirectCfg = Cfg().mvrDirectExtract;
            g_mvrNativeCfg = Cfg().mvrNativeTargets;
            g_mvrMsColorSkipCfg = Cfg().mvrMsColorSkip;
            g_mvrLiveTrackCfg = Cfg().mvrLiveTrackSkip;
            g_mvrLtEarlyCfg = Cfg().mvrLiveTrackEarly;
            g_mvrLtMvrCfg = Cfg().mvrLiveTrackMvr;
            g_mvrFourCfg = Cfg().mvrFourViews;
            mvrpass::SetFourViews(g_mvrFourCfg);
            g_mvrFourMvrCfg = Cfg().mvrFourMvr;
            mvrpass::SetFourPairs(g_mvrFourMvrCfg);
            g_mvrFwdTCfg = Cfg().mvrForwardTransparent;
            g_mvrFwdTLateCfg = Cfg().mvrForwardTransparentLate;
            mvrpass::SetVelocityFill(&FillFocusMotion);
        }
        else if (Cfg().mvrGbuffer && mvrReady)
            Log("MVR G-buffer: off (needs [debug] mvr_vs_patch=1 and the executor patch)");
        const bool cullFound = focus_cull::Available();
        Log("Quad: focus culling %s (scene gather, processor and queue copy %s%s%s)", Cfg().focusCull ? "on" : "off",
            cullFound ? "found" : "NOT FOUND: culling stays off", cullFound ? "" : "; ",
            cullFound ? "" : hooks::Lacks(Module::Cull).c_str());
    });
    g_overlay = g_overlayCfg = Cfg().overlay;
    g_follow = g_followCfg = Cfg().followGaze;
    g_clonesOn = g_clonesCfg = Cfg().clones;
    g_cullOn = g_cullCfg = Cfg().focusCull;
    g_mirrorsCfg = Cfg().mirrorsEvery;
    g_mirrors.Set(g_mirrorsCfg);
    g_envmapCfg = Cfg().envmapEvery;
    g_envmap.Set(g_envmapCfg);
    g_emptyQueue = g_emptyQueueCfg = Cfg().mvrEmptyQueue;
    g_qbOn = g_qbCfg = Cfg().queueBreakdown;
    g_vrOn = g_vrCfg = Cfg().mvrVelocityRecordSkip;
    g_qbWant = g_qbOn ? (1u << OuterL) | (1u << FocusL) : 0;
    g_sunOn = g_sunCfg = Cfg().sunEffects;
    g_taaOn = g_taaCfg = Cfg().taaViews;
    g_motionFixCfg = Cfg().taaMotionFix;
    taaviews::SetMotionFix(g_motionFixCfg);
    LARGE_INTEGER qf{};
    QueryPerformanceFrequency(&qf);
    g_qpcFreq = qf.QuadPart;
    g_profOn = g_profCfg = Cfg().taskProfile;
    g_on = g_installed;
    res.on = g_installed && g_patched;
    if (!g_installed)
        res.why = "the engine hooks are incomplete";
    else if (!g_patched)
        res.why = "the builder patch could not be written";
    return res;
}

void TestFocusTasks(int eye, void* ctx, void* device, uintptr_t bufVtable, void* const* tasks, int n) {
    const int group = FocusL + eye;
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    if (!g_qpcFreq) g_qpcFreq = f.QuadPart;
    auto p = std::make_unique<Profile>();
    p->n = (size_t)n;
    p->entries = std::make_unique<ProfTask[]>(p->n);
    std::map<uintptr_t, uint32_t> sorted;
    for (int i = 0; i < n; ++i) {
        ProfTask& e = p->entries[i];
        e.group = group;
        TaskClassName(tasks[i], e.name, sizeof(e.name));
        NameTask(e);
        sorted[(uintptr_t)tasks[i]] = (uint32_t)i;
    }
    for (const auto& [task, i] : sorted) {
        p->tasks.push_back(task);
        p->entry.push_back(i);
    }
    g_testDevice = (uint8_t*)device;
    g_testBufVt = bufVtable;
    g_swap.ctx = (uint8_t*)ctx;
    g_swap.group = group;
    PublishProfile(p.release());
    for (int i = 0; i < n; ++i) RunTask((uint8_t*)tasks[i]);
    {
        std::lock_guard lock(g_m);
        EmptyQueueRestoreLocked(group);
    }
    PublishProfile(nullptr);
    g_swap = Swap{};
    g_testDevice = nullptr;
    g_testBufVt = 0;
}

void OnFrameStart(const FrameInputs& in) {
    if (!g_on) return;
    g_in = in;
    g_frameStartMs = NowMs();
    // The restore is not gated by the fault flag (a swap left over from the faulting frame).
    Guard("frame", [&] {
        std::lock_guard lock(g_m);
        if (g_swap.ctx) {
            ++g_st.lateRestores;
            RestoreLocked();
        }
        if (g_fault.load(std::memory_order_relaxed)) {
            // Outer only after the fault, but never with stale group addresses (the menu reuses their memory).
            if (g_skipSet.load() && !GroupsAliveLocked()) ClearGroups();
            clones::OnFrameStart(gpu::Context(), false);  // a swap left over goes back
            sunfx::OnFrameStart(gpu::Context(), false);
            taaviews::OnFrameStart(false, false);
            windscreen::OnFrameStart();
            return;
        }
        FinishFrameLocked();
        ++g_frameNo;
        g_frameT0 = NowMs();
        HandleToolsLocked();
        TestSwitchesLocked();
        mvrpass::OnFrameStart(g_mvrOn);  // reports the comparison of the previous shot frame
        HandleShotLocked();
        // DLSS SR: the scene sets only while DLSS runs (setting, hotkey, no failure), else the views' own sizes.
        srprobe::OnFrameStart(gpu::Context());  // S2.1: the probed frame's report, the hotkey
        eyeconsts::OnFrameStart(gpu::Context());
        srcb::OnFrameStart();
        TurnSrOnLocked();
        if (g_focus.engaged && g_srOn) ApplySrScalesLocked();
        const bool srNow = g_srOn && dlaa::SrWanted();
        clones::SetSrActive(srNow);
        mvrpass::SetSrActive(srNow);
        clones::OnFrameStart(gpu::Context(), g_clonesOn && g_focus.on);
        sunfx::SetBonnetFromOuter(Cfg().bonnetFromOuter);
        sunfx::SetBonnetOneImage(Cfg().bonnetOneImage && g_in.eyesParallel);
        sunfx::OnFrameStart(gpu::Context(), g_sunOn && g_focus.on && !g_frameSkip);
        mvrvs::OnFrameStart(gpu::Context());
        mvrps::OnFrameStart(gpu::Context());
        taaviews::OnFrameStart(g_taaOn && !g_frameSkip, g_shotFrame);
        windscreen::OnFrameStart();
        dlaa::SetShotFrame(g_shotFrame);
    });
}

const char* SourceName(int src) {
    switch (src) {
        case SrcLive: return "live";
        case SrcHeld: return "held";
        case SrcFixed: return "fixed";
        case SrcFrozen: return "frozen";
        default: return "";
    }
}

FrameWindow SetGaze(bool ok, const float ndcL[2], const float ndcR[2], bool benchmark) {
    FrameWindow fw;
    if (!g_on) return fw;
    Safe("SetGaze", [&] {
        std::lock_guard lock(g_m);
        const double now = NowMs();
        if (!g_gazeFrozen) {
            g_gazeOk = ok;
            g_gaze[0][0] = ndcL[0];
            g_gaze[0][1] = ndcL[1];
            g_gaze[1][0] = ndcR[0];
            g_gaze[1][1] = ndcR[1];
            if (ok) {
                g_haveGood = true;
                g_goodMs = now;
                memcpy(g_good, g_gaze, sizeof(g_good));
            }
        }
        if (!g_focus.on) return;
        const Config& c = Cfg();
        // The window's center: the gaze (live, frozen, or the last valid one for gaze_hold_s) or the fixed center.
        const float(*ndc)[2] = nullptr;
        int src = SrcFixed;
        bool lost = false;
        if (g_follow && g_gazeFrozen) {
            if (g_gazeOk) {
                ndc = g_gaze;
                src = SrcFrozen;
            }
        } else if (g_follow && !benchmark) {
            if (g_gazeOk) {
                ndc = g_gaze;
                src = SrcLive;
            } else if (g_haveGood && now - g_goodMs <= c.gazeHoldS * 1000.0) {
                ndc = g_good;
                src = SrcHeld;
            } else {
                lost = true;
            }
        }
        if (lost != g_lost) {
            g_lost = lost;
            if (lost) ++g_st.gazeLost;
            if (g_lostLogs < kLostLogs && (lost || src == SrcLive)) {
                ++g_lostLogs;
                Log("Quad: frame %llu: %s%s", (unsigned long long)g_frameNo,
                    lost ? "no valid gaze for longer than gaze_hold_s, focus window at the fixed center"
                         : "valid gaze again, focus window follows it",
                    g_lostLogs == kLostLogs ? " (further losses only counted in the stats)" : "");
            }
        }
        if (benchmark != g_benchWindow) {
            g_benchWindow = benchmark;
            if (g_follow)
                Log("Quad: benchmark %s: focus window %s", benchmark ? "on" : "off",
                    !benchmark      ? "follows the gaze again"
                    : g_gazeFrozen ? "at the frozen gaze"
                                   : "at the fixed center (freeze the gaze first to measure elsewhere)");
        }
        for (int i = 0; i < 2; ++i) {
            focus::Eye& e = g_window.eye[i];
            e = g_focus.geo.eye[i];
            float cx = 0, cy = 0;
            WindowCenter(e, i, ndc ? ndc[i] : nullptr, cx, cy);
            focus::Place(g_focus.geo, e, cx, cy);
            g_fovY[i] = std::fabs(std::atan(e.b) - std::atan(e.t));
            g_fovY[2 + i] = std::fabs(std::atan(e.fb) - std::atan(e.ft));
        }
        if (g_graph.ok) {
            // Placed again in this frame: counted once (not at all when the stats started over in between).
            if (g_window.frame == g_frameNo && g_st.bySource[g_window.src]) --g_st.bySource[g_window.src];
            ++g_st.bySource[src];
        }
        g_window.frame = g_frameNo;
        g_window.src = src;
        if (g_shotFrame) ShotRectsLocked(g_window.eye);
        fw.src = src;
        fw.x0 = g_window.eye[0].x0;
        fw.y0 = g_window.eye[0].y0;
    });
    return fw;
}

namespace {

void ReleaseDeviceObjectsLocked() {
    ReleaseCopies();
    fixdepth::Release();
    if (g_composer.release) g_composer.release();
    shots::Cancel();
    g_shotFrame = false;
}

// The OMSetRenderTargets hook, once: the vtable is shared by every immediate context of d3d11.dll, so it survives a
// device change.
bool OmHookLocked(ID3D11DeviceContext* imm) {
    static bool tried = false;
    if (tried) return g_d3dHooked;
    tried = true;
    g_d3dHooked = ctxhooks::Create(imm, kSlotOMSetRenderTargets, (void*)D_OMSetRenderTargets, (void**)&o_omSetRt,
                                   "OMSetRenderTargets");
    Log("Quad: D3D11 hook %s (OMSetRenderTargets, finds the texture each CEndEye writes)",
        g_d3dHooked ? "installed" : "FAILED");
    return g_d3dHooked;
}

// After gpu::OnSubmitTexture or gpu::OnDevice: a new device invalidates every object made with the old one; the first
// device gets the D3D11 hooks.
void DeviceLocked() {
    const uint32_t gen = gpu::Generation();
    if (gen != g_gen) {
        if (g_gen) Log("Quad: D3D11 device changed: copies, composition and a pending shot dropped");
        ReleaseDeviceObjectsLocked();
        g_gen = gen;
    }
    static bool tried = false;
    ID3D11DeviceContext* imm = gpu::Context();
    if (!imm || tried) return;
    tried = true;
    if (!OmHookLocked(imm)) return;
    if (g_d3dHooked) clones::InstallD3DHooks(imm);
    if (g_d3dHooked) mvrpass::InstallD3DHooks(imm);
    // S2.1: constants after TAA at the view size (S2.2: the instanced draws through mvr_pass's hooks when it has them)
    if (g_d3dHooked) srcb::Prepare(imm);
    if (g_d3dHooked && g_srOn) srcb::Install(imm, !mvrpass::InstancedDrawHooks());
    if (g_d3dHooked && g_srOn) srprobe::Install(imm);  // S2.1 probe (only with [debug] sr_probe_key)
}

}  // namespace

void OnSubmitBegin(int eye, void* tex) {
    if (!g_on) return;
    Safe("Submit", [&] {
        if (!tex) return;
        std::lock_guard lock(g_m);
        g_lastSubmit[eye == 1 ? 1 : 0] = tex;
        DeviceLocked();
    });
}

void OnDevice() {
    if (!g_on) return;
    Safe("device", [&] {
        std::lock_guard lock(g_m);
        DeviceLocked();
    });
}

void ReleaseDeviceObjects() {
    if (!g_on) return;
    Guard("ReleaseDeviceObjects", [&] {
        std::lock_guard lock(g_m);
        ReleaseDeviceObjectsLocked();
    });
}

void WatchEyeOutputs(void* device) {
    if (!g_on || !device) return;
    Safe("WatchEyeOutputs", [&] {
        std::lock_guard lock(g_m);
        if (g_watchCtx) return;
        ID3D11Device* dev = nullptr;
        if (FAILED(static_cast<IUnknown*>(device)->QueryInterface(__uuidof(ID3D11Device), (void**)&dev)) || !dev) return;
        dev->GetImmediateContext(&g_watchCtx);
        dev->Release();
        if (g_watchCtx && OmHookLocked(g_watchCtx))
            Log("Quad: the entry's device %p is watched until the eye groups write an eye target", device);
    });
}

bool EyeOutputSeen() { return g_eyeSeen.load(std::memory_order_relaxed); }

void AdjustSize(const ReadViews& read, uint32_t* w, uint32_t* h) {
    if (Cfg().quadMode != QuadMode::Quad) return;
    Guard("AdjustSize", [&] {
        std::lock_guard lock(g_m);
        SetupLocked(read);
        if (!g_focus.on || !w || !h) return;
        *w = g_focus.gameW;
        *h = g_focus.gameH;
    });
}

bool SetupSizes(const ReadViews& read, const Sizes& sizes) {
    if (Cfg().quadMode != QuadMode::Quad) return false;
    bool on = false;
    Guard("SetupSizes", [&] {
        std::lock_guard lock(g_m);
        SetupLocked(read, &sizes);
        on = g_focus.on;
    });
    return on;
}

bool Engaged() { return g_focus.engaged; }

void* PrepareSubmit(int eye, void* tex, bool fullBounds) {
    void* out = nullptr;
    // After a fault the per-frame state is frozen, but no swap happens any more: both game textures are eye views.
    if (!g_on || g_fault.load(std::memory_order_relaxed)) return out;
    Guard("PrepareSubmit", [&] {
        std::lock_guard lock(g_m);
        if (!g_focus.on || !g_graph.ok || !tex) return;
        const int e = eye == 1 ? 1 : 0;
        // Outer's output when it rendered into a clone of this Submit texture (M7.4): the game texture is stale, so
        // SteamVR gets the clone (it scales a smaller texture itself).
        auto outerClone = [&](int g) -> bool {
            void* o = g_run[g].out;
            if (!o || o == tex || clones::Original(o) != tex) return false;
            out = o;
            if (!g_cloneSubmitLogged) {
                g_cloneSubmitLogged = true;
                Log("Quad: %s eye goes to the compositor as outer's clone %s (no composition)", e ? "right" : "left",
                    DescribeTex(o).c_str());
            }
            return true;
        };
        // Outer only: the focus groups did not run, so both game textures (or outer's clones of them) hold outer.
        if (g_frameSkip) {
            outerClone(e ? OuterR : OuterL);
            return;
        }
        const bool fullFrame = g_began == 0xF && g_ended == 0xF;
        if (Cfg().quadCompose) {
            ID3D11Texture2D* composed = ComposeLocked(e, tex, fullBounds);
            // Watchdog: the focus groups ran, but the eyes keep going out without the composition.
            if (e && fullFrame) {
                g_noComposeRun = composed ? 0 : g_noComposeRun + 1;
                if (g_noComposeRun == kWatchFrames && g_execPatched && !g_autoOuter[0]) {
                    snprintf(g_autoOuter, sizeof(g_autoOuter), "%d frames without the composition (%s)",
                             kWatchFrames, g_noCompose[1][0] ? g_noCompose[1] : "see the Quad lines");
                    Log("Quad: watchdog: %s; OUTER ONLY from the next frame until the next builder call or the outer-only "
                        "hotkey", g_autoOuter);
                }
            }
            if (composed) {
                out = composed;
                ++g_st.composed[e];
                if (g_shotFrame) shots::Grab(gpu::Context(), composed, kComposed + e);
                return;
            }
        }
        // Without the composition SteamVR gets outer alone: the left Submit texture (or outer's clone of it) holds
        // outer L, the right one ends the frame with focus R, so the right eye gets the outer R copy.
        if (!e) {
            ++g_st.outerOnly[0];
            outerClone(OuterL);
            return;
        }
        const Copy& c = g_copy[CopyOuterR];
        if (!c.frame || !c.tex || !fullFrame) {
            ++g_st.rightAsIs;
            return;
        }
        out = c.tex;
        ++g_st.outerOnly[1];
        if (!g_rightLogged) {
            g_rightLogged = true;
            Log("Quad: right eye goes to the compositor as the outer R copy %p (game texture %p ends the frame with "
                "focus R)", (void*)c.tex, tex);
        }
    });
    return out;
}

namespace {

char g_noViews[160] = "";  // TakeViews: the last reason logged

void NoViewsLocked(const char* why) {
    if (strcmp(g_noViews, why) == 0) return;
    snprintf(g_noViews, sizeof(g_noViews), "%s", why);
    Log("Quad: no focus views for the runtime (%s): outer alone where this frame has it", why);
}

void Tangents(const focus::Eye& w, float outer[4], float focus[4]) {
    // focus::Eye's b is the upper edge and t the lower one (y up).
    const float o[4] = {w.l, w.r, w.b, w.t}, f[4] = {w.fl, w.fr, w.fb, w.ft};
    memcpy(outer, o, sizeof(o));
    memcpy(focus, f, sizeof(f));
}

const char* TakeViewsLocked(Views4& v) {
    if (!g_focus.on || !g_graph.ok) return "no focus groups (no session sizes, a menu or a track loading)";
    if (!g_began && !g_ended) return "no eye groups ran in this frame";
    const bool fullFrame = g_began == 0xF && g_ended == 0xF;
    if (!g_frameSkip) {
        EyeSrc s[2];
        const char* why = ViewsLocked(0, nullptr, s[0]);
        if (!why) why = ViewsLocked(1, nullptr, s[1]);
        // Watchdog: the focus groups ran, but their views keep missing.
        if (fullFrame) {
            g_noComposeRun = why ? g_noComposeRun + 1 : 0;
            if (g_noComposeRun == kWatchFrames && g_execPatched && !g_autoOuter[0]) {
                snprintf(g_autoOuter, sizeof(g_autoOuter), "%d frames without the focus views (%s)", kWatchFrames,
                         why ? why : "see the Quad lines");
                Log("Quad: watchdog: %s; OUTER ONLY from the next frame until the next builder call or the outer-only "
                    "hotkey", g_autoOuter);
            }
        }
        for (int e = 0; e < 2; ++e)
            if (s[e].game) s[e].game->Release();  // the groups' own output, alive while the game keeps it
        if (!why) {
            // [nr] mode=final as in ComposeLocked: the entry takes NR's copies (same size and format); the left eye's
            // call gets the right eye's images for one evaluation with [nr] batch=1.
            if (nr::WantedFinal()) {
                ID3D11DeviceContext* imm = gpu::Context();
                ID3D11Texture2D* rightFocus = s[1].focus;
                ID3D11Texture2D* rightOuter = s[1].outer;
                nr::ProcessFinal(imm, 0, s[0].focus, s[0].outer, rightFocus, rightOuter);
                nr::ProcessFinal(imm, 1, s[1].focus, s[1].outer, nullptr, nullptr);
            }
            for (int e = 0; e < 2; ++e) {
                EyeViews& ev = v.eye[e];
                ev.outer = s[e].outer;
                ev.focus = s[e].focus;
                ev.layout = s[e].l;
                Tangents(g_run[e ? FocusR : FocusL].win, ev.outerTan, ev.focusTan);
                ++g_st.composed[e];
            }
            g_noViews[0] = 0;
            return nullptr;
        }
        NoViewsLocked(why);
    }
    // Outer alone: outer L as its group wrote it; outer R as its group wrote it in an outer-only frame, else this
    // frame's copy (focus R wrote over it).
    const Copy& copyR = g_copy[CopyOuterR];
    void* outer[2] = {g_run[OuterL].out, g_frameSkip ? g_run[OuterR].out : copyR.frame ? copyR.tex : nullptr};
    if ((g_ended & 0x3u) != 0x3u || !outer[0] || !outer[1]) {
        ++g_st.rightAsIs;
        return "no outer images of this frame";
    }
    for (int e = 0; e < 2; ++e) {
        ID3D11Texture2D* t = nullptr;
        if (FAILED(static_cast<IUnknown*>(outer[e])->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) || !t)
            return "an outer output is not an ID3D11Texture2D";
        t->Release();
        EyeViews& ev = v.eye[e];
        const focus::Eye& w = WindowEyeLocked(e);
        EyeLayout& l = ev.layout;
        l.gridW = g_focus.geo.gridW;
        l.gridH = g_focus.geo.gridH;
        if (!TexSize(t, l.outerW, l.outerH)) return "no size of an outer texture";
        l.focusTexW = l.outerW;
        l.focusTexH = l.outerH;
        l.focusW = g_focus.geo.focusW;
        l.focusH = g_focus.geo.focusH;
        l.x0 = w.x0;
        l.y0 = w.y0;
        ev.outer = ev.focus = t;
        Tangents(w, ev.outerTan, ev.focusTan);
    }
    ++g_st.outerOnly[0];
    ++g_st.outerOnly[1];
    v.outerOnly = true;
    return nullptr;
}

}  // namespace

bool TakeViews(Views4& v, const char** why) {
    v = Views4{};
    const char* reason = "a fault in the render library";
    bool ok = false;
    if (!g_on)
        reason = "quad views off";
    else if (g_fault.load(std::memory_order_relaxed))
        reason = "quad views stopped after a fault";
    else
        Guard("TakeViews", [&] {
            std::lock_guard lock(g_m);
            const char* r = TakeViewsLocked(v);
            ok = !r;
            reason = r ? r : "";
        });
    if (!ok) v = Views4{};
    if (why) *why = ok ? "" : reason;
    return ok;
}

bool Faulted() { return g_on && g_fault.load(std::memory_order_relaxed); }

void LogStats(bool totals) {
    if (!g_installed) return;
    Safe("LogStats", [&] {
        std::lock_guard lock(g_m);
        if (!g_st.frames && !g_tot.frames) return;
        AddStats(g_tot, g_st);
        LogStatsLocked(totals ? g_tot : g_st, totals ? " (session total)" : "");
        if (!totals) {
            LogProfileLocked(g_st);
            if (g_qbOn) g_qbWant = (1u << OuterL) | (1u << FocusL);
            double groupMs[kGroups] = {};
            for (int g = 0; g < kGroups; ++g) groupMs[g] = g_st.full ? g_st.cpuMs[g] / g_st.full : 0;
            hookprof::LogStats(groupMs);
            memcpy(g_lastWindowMs, groupMs, sizeof(groupMs));
        }
        g_st = Stats{};
        clones::LogStats(totals);
        srcb::LogStats(totals);
        sunfx::LogStats(totals);
        mvrvs::LogStats(totals);
        mvrps::LogStats(totals);
        mvrpass::LogStats(totals);
        taaviews::LogStats(totals);
        windscreen::LogStats();
        imgcheck::LogStats(totals);
        if (g_fixSink.load(std::memory_order_relaxed)) {
            const FixStats n{g_fixReads.exchange(0), g_fixNoDepth.exchange(0), g_fixFailed.exchange(0)};
            g_fixTot.reads += n.reads;
            g_fixTot.noDepth += n.noDepth;
            g_fixTot.failed += n.failed;
            const FixStats& o = totals ? g_fixTot : n;
            Log("Quad convergence%s: depth reads %llu, frames without outer L's linear depth %llu, reads not made %llu",
                totals ? " (session total)" : "", (unsigned long long)o.reads, (unsigned long long)o.noDepth,
                (unsigned long long)o.failed);
        }
    });
}

void SetFixationSink(FixationSink sink) { g_fixSink.store(sink, std::memory_order_relaxed); }

void SetGroupsSink(GroupsSink sink) { g_groupsSink.store(sink, std::memory_order_relaxed); }

void SetFixationAim(bool valid, float tanX, float tanY) {
    std::lock_guard lock(g_fixM);
    g_fixAimValid = valid;
    g_fixAim[0] = tanX;
    g_fixAim[1] = tanY;
}

void SetFixationFar(float metres) {
    std::lock_guard lock(g_fixM);
    if (metres > 0) g_fixFar = metres;
}

void LastWindowCpu(double groupMs[4]) {
    std::lock_guard lock(g_m);
    memcpy(groupMs, g_lastWindowMs, sizeof(g_lastWindowMs));
}

// ---------------------------------------------------------------- benchmark sequence switches

namespace {

struct Switch {
    const char* name;
    bool mvr;  // needs the MVR pass installed
    int lo, hi;
    int (*get)();
    void (*set)(int);
};

const Switch kSwitches[] = {
    {"mvr", true, 0, 1, [] { return (int)g_mvrOn; }, [](int v) { g_mvrOn = v != 0; }},
    {"focus_cull", false, 0, 1, [] { return (int)g_cullOn; }, [](int v) { g_cullOn = v != 0; }},
    {"mirrors_every", false, 1, mirrors::kMaxEvery, [] { return g_mirrors.Every(); }, [](int v) { g_mirrors.Set(v); }},
    {"envmap_every", false, 1, envmap::kMaxEvery, [] { return g_envmap.Every(); }, [](int v) { g_envmap.Set(v); }},
    {"clones", false, 0, 1, [] { return (int)g_clonesOn; }, [](int v) { g_clonesOn = v != 0; }},
    {"sun_effects", false, 0, 1, [] { return (int)g_sunOn; }, [](int v) { g_sunOn = v != 0; }},
    // Image check test: the focus projection from a spoiled window (ProjectionWindowLocked).
    {"focus_break", false, 0, 3, [] { return g_focusBreak; }, [](int v) { g_focusBreak = v; }},
    {"taa_views", false, 0, 1, [] { return (int)g_taaOn; }, [](int v) { g_taaOn = v != 0; }},
    {"taa_motion_fix", false, 0, 1, [] { return (int)taaviews::GetMotionFix(); },
     [](int v) { taaviews::SetMotionFix(v != 0); }},
    {"taa_mv_jitter", false, 0, 1, [] { return (int)taaviews::GetVelocityJitter(); },
     [](int v) { taaviews::SetVelocityJitter(v != 0); }},
    {"windscreen", false, 0, 1, [] { return (int)windscreen::GetLayers(); },
     [](int v) { windscreen::SetLayers(v != 0); }},
    {"windscreen_depth", false, 0, 3, [] { return windscreen::GetDepth(); }, [](int v) { windscreen::SetDepth(v); }},
    {"outer_only", false, 0, 1, [] { return (int)g_userOuter; }, [](int v) { g_userOuter = v != 0; }},
    {"follow_gaze", false, 0, 1, [] { return (int)g_follow; }, [](int v) { g_follow = v != 0; }},
    {"gaze_overlay", false, 0, 1, [] { return (int)g_overlay; }, [](int v) { g_overlay = v != 0; }},
    {"task_profile", false, 0, 1, [] { return (int)g_profOn.load(); }, [](int v) { g_profOn = v != 0; }},
    {"clones_map_cache", false, 0, 3, [] { return clones::GetMapCache(); }, [](int v) { clones::SetMapCache(v); }},
    {"clones_lt_full", false, 0, 1, [] { return (int)clones::GetLiveTrackFull(); },
     [](int v) { clones::SetLiveTrackFull(v != 0); }},
    {"ms_dims", false, 0, 1, [] { return (int)clones::GetMsDims(); }, [](int v) { clones::SetMsDims(v != 0); }},
    {"hook_profile", false, 0, 1, [] { return (int)hookprof::On(); }, [](int v) { hookprof::SetOn(v != 0); }},
    {"hook_fast", false, 0, 1, [] { return (int)hookprof::Fast(); }, [](int v) { hookprof::SetFast(v != 0); }},
    {"mvr_early", true, 0, mvrpass::kEarlyModes - 1, [] { return mvrpass::GetEarly(); },
     [](int v) { mvrpass::SetEarly(v); }},
    {"mvr_mode", true, 0, (int)mvrpass::Mode::Overwrite, [] { return (int)mvrpass::GetMode(); },
     [](int v) { mvrpass::SetMode((mvrpass::Mode)v); }},
    {"mvr_forward", true, 0, 1, [] { return (int)mvrpass::GetForward(); }, [](int v) { mvrpass::SetForward(v != 0); }},
    {"mvr_forward_depth", true, 0, mvrpass::kForwardDepthModes - 1, [] { return mvrpass::GetForwardDepth(); },
     [](int v) { mvrpass::SetForwardDepth(v); }},
    {"mvr_ms_color_skip", true, 0, 1, [] { return (int)mvrpass::GetMsColorSkip(); },
     [](int v) { mvrpass::SetMsColorSkip(v != 0); }},
    {"mvr_livetrack_skip", true, 0, 1, [] { return (int)mvrpass::GetLiveTrackSkip(); },
     [](int v) { mvrpass::SetLiveTrackSkip(v != 0); }},
    {"mvr_livetrack_mvr", true, 0, 2, [] { return mvrpass::GetLiveTrackMvr(); },
     [](int v) { mvrpass::SetLiveTrackMvr(v); }},
    {"mvr_velocity", true, 0, 1, [] { return (int)mvrmotion::Enabled(); }, [](int v) { mvrmotion::SetEnabled(v != 0); }},
    {"mvr_velocity_skip", true, 0, 1, [] { return (int)mvrpass::GetVelocitySkip(); },
     [](int v) { mvrpass::SetVelocitySkip(v != 0); }},
    {"mvr_gbuffer_ps", true, 0, 1, [] { return (int)mvrpass::GetGbufferPs(); },
     [](int v) { mvrpass::SetGbufferPs(v != 0); }},
    {"mvr_direct_extract", true, 0, 1, [] { return (int)mvrpass::GetDirectExtract(); },
     [](int v) { mvrpass::SetDirectExtract(v != 0); }},
    {"mvr_bind_skip", true, 0, 1, [] { return (int)mvrpass::GetBindSkip(); },
     [](int v) { mvrpass::SetBindSkip(v != 0); }},
    {"mvr_state_track", true, 0, mvrpass::kStateTrackModes - 1, [] { return mvrpass::GetStateTrack(); },
     [](int v) { mvrpass::SetStateTrack(v); }},
    {"mvr_native_targets", true, 0, 1, [] { return (int)mvrpass::GetNativeTargets(); },
     [](int v) { mvrpass::SetNativeTargets(v != 0); }},
    {"mvr_empty_queue", true, 0, 1, [] { return (int)g_emptyQueue; }, [](int v) { g_emptyQueue = v != 0; }},
    {"mvr_forward_transparent", true, 0, 2, [] { return mvrpass::GetForwardTransparent(); },
     [](int v) { mvrpass::SetForwardTransparent(v); }},
    {"mvr_forward_transparent_late", true, 0, 1, [] { return (int)mvrpass::GetForwardTransparentLate(); },
     [](int v) { mvrpass::SetForwardTransparentLate(v != 0); }},
    // 1: a task map with PS resources (and CForwardRender's binds, MVR forward map) in the next frame, once.
    {"mvr_map", true, 0, 1, [] { return 0; }, [](int v) {
         if (!v) return;
         g_mapNext = true;
         Log("Quad: MVR task map with PS resources in the next frame (switch)");
     }},
    {"mvr_four_views", true, 0, mvrpass::kFourModes - 1, [] { return mvrpass::GetFourViews(); }, [](int v) { mvrpass::SetFourViews(v); }},
    {"mvr_four_mvr", true, 0, 1, [] { return (int)mvrpass::GetFourPairs(); }, [](int v) { mvrpass::SetFourPairs(v != 0); }},
    // Diagnosis: the frame without outer R's G-buffer and forward passes (the right eye's picture is wrong).
    {"mvr_outer_r_skip", true, 0, 1, [] { return (int)mvrpass::GetOuterRSkip(); },
     [](int v) { mvrpass::SetOuterRSkip(v != 0); }},
    {"mvr_velocity_record_skip", true, 0, 1, [] { return (int)g_vrOn; }, [](int v) {
         g_vrOn = v != 0;
         if (g_vrOn) {
             g_vrStopped = false;
             g_vrStops = 0;
         }
     }},
    {"nr", false, 0, 1, [] { return (int)nr::Active(); }, [](int v) { nr::SetActive(v != 0); }},
    {"nr_outer", false, 0, 1, [] { return nr::GetKnob(nr::Knob::Outer); },
     [](int v) { nr::SetKnob(nr::Knob::Outer, v); }},
    {"nr_batch", false, 0, 1, [] { return nr::GetKnob(nr::Knob::Batch); },
     [](int v) { nr::SetKnob(nr::Knob::Batch, v); }},
    {"nr_outer_res", false, 1, 4, [] { return nr::GetKnob(nr::Knob::OuterRes); },
     [](int v) { nr::SetKnob(nr::Knob::OuterRes, v); }},
    {"nr_outer_area", false, 50, 100, [] { return nr::GetKnob(nr::Knob::OuterArea); },
     [](int v) { nr::SetKnob(nr::Knob::OuterArea, v); }},
    {"nr_preset", false, 0, 3, [] { return nr::GetKnob(nr::Knob::Preset); },
     [](int v) { nr::SetKnob(nr::Knob::Preset, v); }},
    {"nr_style", false, 0, 3, [] { return nr::GetKnob(nr::Knob::Style); },
     [](int v) { nr::SetKnob(nr::Knob::Style, v); }},
    {"nr_strength", false, 0, 300, [] { return nr::GetKnob(nr::Knob::Strength); },
     [](int v) { nr::SetKnob(nr::Knob::Strength, v); }},
    {"nr_outer_separate", false, 0, 1, [] { return nr::GetKnob(nr::Knob::OuterSeparate); },
     [](int v) { nr::SetKnob(nr::Knob::OuterSeparate, v); }},
    {"queue_breakdown", false, 0, 1, [] { return (int)g_qbOn; }, [](int v) {
         g_qbOn = v != 0;
         g_qbWant = g_qbOn ? (1u << OuterL) | (1u << FocusL) : 0;
     }},
    // DLSS, over the ini (-1 = the ini's): presets as NVIDIA numbers them (10 J, 11 K, 12 L, 13 M), scales in percent.
    {"dlss_preset", false, -1, 15, [] { return dlaa::GetPresetSwitch(0); }, [](int v) { dlaa::SetPresetSwitch(0, v); }},
    {"dlss_game_taa", false, 0, 1, [] { return dlaa::GetGameTaaSwitch(); }, [](int v) { dlaa::SetGameTaaSwitch(v); }},
    {"dlss_upscaler", false, 0, 1, [] { return dlaa::GetUpscalerSwitch(); }, [](int v) { dlaa::SetUpscalerSwitch(v); }},
    {"dlss_jitter", false, -1, 2, [] { return dlaa::GetJitterSwitch(); }, [](int v) { dlaa::SetJitterSwitch(v); }},
    {"dlss_preset_outer", false, -1, 15, [] { return dlaa::GetPresetSwitch(1); },
     [](int v) { dlaa::SetPresetSwitch(1, v); }},
    {"dlss_preset_focus", false, -1, 15, [] { return dlaa::GetPresetSwitch(2); },
     [](int v) { dlaa::SetPresetSwitch(2, v); }},
    {"dlss_scale_outer", false, -1, 100, [] { return g_srScaleSwitch[0]; }, [](int v) { g_srScaleSwitch[0] = v; }},
    {"dlss_scale_focus", false, -1, 100, [] { return g_srScaleSwitch[1]; }, [](int v) { g_srScaleSwitch[1] = v; }},
    // Texture mip bias under DLSS (samplers.h): -1 the ini's ([dlaa] mip_bias), 0 off, 1 on.
    {"dlss_mip_bias", false, -1, 1, [] { return samplers::GetSwitch(); }, [](int v) { samplers::SetSwitch(v); }},
};

const Switch* FindSwitch(const std::string& name, std::string* why) {
    for (const Switch& s : kSwitches) {
        if (name != s.name) continue;
        if (s.mvr && !mvrpass::On()) {
            if (why) *why = name + ": MVR is not installed ([debug] mvr_gbuffer=1)";
            return nullptr;
        }
        // A step that could not take effect would measure the wrong thing under its label.
        if (name.rfind("dlss_", 0) == 0 && !Cfg().dlaa) {
            if (why) *why = name + ": NVIDIA DLSS is off ([dlaa] mode)";
            return nullptr;
        }
#ifndef QVFR_HAVE_DLSS
        if (name.rfind("dlss_scale", 0) == 0) {
            if (why) *why = name + ": this build has no DLSS";
            return nullptr;
        }
#endif
        return &s;
    }
    if (why) {
        *why = "unknown switch \"" + name + "\" (known:";
        for (const Switch& s : kSwitches) *why += std::string(" ") + s.name;
        *why += ")";
    }
    return nullptr;
}

// Test scenarios ([debug] test_key, FrameInputs::testSwitches): when the step changes, the switches the previous
// step set get their earlier values back and the new step's are set.
int g_testSwitchStep = 0;
std::vector<std::pair<const Switch*, int>> g_testSaved;  // switch, its value before the step

void TestSwitchesLocked() {
    const int step = g_in.testStep;
    if (step == g_testSwitchStep) return;
    g_testSwitchStep = step;
    for (auto it = g_testSaved.rbegin(); it != g_testSaved.rend(); ++it) it->first->set(it->second);
    g_testSaved.clear();
    const std::string spec = g_in.testSwitches ? g_in.testSwitches : "";
    for (size_t pos = 0; pos < spec.size();) {
        size_t end = spec.find(',', pos);
        if (end == std::string::npos) end = spec.size();
        const std::string item = spec.substr(pos, end - pos);
        pos = end + 1;
        const size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        std::string name = item.substr(0, eq);
        name.erase(0, name.find_first_not_of(' '));
        name.erase(name.find_last_not_of(' ') + 1);
        const int value = atoi(item.c_str() + eq + 1);
        std::string why;
        const Switch* s = FindSwitch(name, &why);
        if (!s || value < s->lo || value > s->hi) {
            Log("Quad: test scenario %d: %s not set (%s)", step, item.c_str(), s ? "out of range" : why.c_str());
            continue;
        }
        g_testSaved.emplace_back(s, s->get());
        s->set(value);
        Log("Quad: test scenario %d: %s (was %d)", step, item.c_str(), g_testSaved.back().second);
    }
}

}  // namespace

bool GetSwitch(const std::string& name, int& value, std::string* why) {
    bool ok = false;
    Safe("GetSwitch", [&] {
        std::lock_guard lock(g_m);
        if (const Switch* s = FindSwitch(name, why)) {
            value = s->get();
            ok = true;
        }
    });
    return ok;
}

bool SetSwitch(const std::string& name, int value, std::string* why) {
    bool ok = false;
    Safe("SetSwitch", [&] {
        std::lock_guard lock(g_m);
        const Switch* s = FindSwitch(name, why);
        if (!s) return;
        if (value < s->lo || value > s->hi) {
            if (why) *why = name + "=" + std::to_string(value) + ": out of range " + std::to_string(s->lo) + ".." +
                            std::to_string(s->hi);
            return;
        }
        s->set(value);
        ok = true;
    });
    return ok;
}

bool ViewFovY(int group, float& radians) {
    if (group < 0 || group >= kGroups) return false;
    radians = g_fovY[group].load(std::memory_order_relaxed);
    return radians > 0;
}

Info GetInfo() {
    Info i;
    Safe("GetInfo", [&] {
        std::lock_guard lock(g_m);
        i.on = g_on && g_focus.on;
        i.mvr = g_mvrOn && mvrpass::On() && !mvrpass::SlotOff();
        i.dfr = g_focus.dfr;
        i.outerW = g_focus.outerW;
        i.outerH = g_focus.outerH;
        i.focusW = g_focus.focusTexW;
        i.focusH = g_focus.focusTexH;
        i.sceneOuterW = g_srSizes[0];
        i.sceneOuterH = g_srSizes[1];
        i.sceneFocusW = g_srSizes[2];
        i.sceneFocusH = g_srSizes[3];
        i.src = i.on ? g_window.src : SrcNone;
        i.mvrInstalled = mvrpass::On();
        i.gridW = g_focus.geo.gridW;
        i.gridH = g_focus.geo.gridH;
        i.windowW = g_focus.geo.focusW;
        i.windowH = g_focus.geo.focusH;
    });
    return i;
}

MultiView MultiViewNow() {
    if (!Cfg().mvr) return MultiView::Off;
    if (!g_mvrOn.load(std::memory_order_relaxed) || !mvrpass::On() || mvrpass::SlotOff()) return MultiView::Stopped;
    return mvrpass::Instanced() ? MultiView::Instancing : MultiView::Nvidia;
}

std::string Describe() {
    if (Cfg().quadMode != QuadMode::Quad) return "Quad: off";
    char buf[1536] = "Quad: (error)";
    Guard("Describe", [&] {
        std::lock_guard lock(g_m);
        char focus[512] = "no focus window (the game renders at the SteamVR size)";
        const focus::Geometry& g = g_focus.geo;
        if (g_focus.on)
            snprintf(focus, sizeof(focus),
                     "game size %u x %u of %u x %u (outer wants %u x %u, focus %u x %u in a %u x %u %s window), focus "
                     "window %s (now: %s), focus projection %s, %s",
                     g_focus.gameW, g_focus.gameH, g.gridW, g.gridH, g_focus.outerW, g_focus.outerH, g_focus.focusTexW,
                     g_focus.focusTexH, g.focusW, g.focusH, g_focus.dfr ? "DFR" : "FFR",
                     g_follow ? "follows the gaze (DFR)" : "fixed (FFR)", SourceName(g_window.src),
                     g_focus.projFailed ? "OFF after a check (see log)" : "on",
                     Cfg().quadCompose ? "composition on (margin and feather in the log)"
                                       : "composition off (outer only)");
        char view[256];
        if (!g_execPatched)
            snprintf(view, sizeof(view), "no quad <-> outer only switch (executor not patched)");
        else if (g_frameSkip)
            snprintf(view, sizeof(view), "OUTER ONLY now (%s)", g_autoOuter[0] ? g_autoOuter : "hotkey");
        else
            snprintf(view, sizeof(view), "quad now");
        const char* cull = g_cullFault     ? "focus culling stopped after an engine fault"
                           : g_cull.failed ? "focus culling off after failed checks"
                           : g_cullOn      ? "focus culling on"
                                           : "focus culling off";
        snprintf(buf, sizeof(buf), "Quad: mode quad, %s, builder patch %s, focus groups %s, %s, %s, %s, %s, %s, %s, %s, %s, %s%s",
                 g_installed ? "engine hooks on" : "engine hooks off", g_patched ? "on" : "off",
                 g_graph.ok ? "running" : "not running", focus, view, cull, clones::Describe().c_str(),
                 sunfx::Describe().c_str(), taaviews::Describe().c_str(), mvrvs::Describe().c_str(),
                 mvrps::Describe().c_str(), mvrpass::Describe().c_str(), g_fault ? ", stopped after an exception" : "");
    });
    return buf;
}

const char* RunSuffix() {
    const char* s = "";
    Guard("RunSuffix", [&] {
        std::lock_guard lock(g_m);
        if (g_patched && g_graph.ok) s = g_frameSkip ? "_outeronly" : "_quad";
    });
    return s;
}

void Shutdown() {
    if (!g_installed) return;
    g_on = false;
    srprobe::Shutdown();
    eyeconsts::Shutdown();
    srcb::Shutdown();
    // The patch goes first: a builder call without the ctor hooks must not see the patched loop.
    Guard("Shutdown", [&] {
        std::lock_guard lock(g_m);
        if (g_patched) g_patched = !WritePatch(false);
    });
    // A patch still in place keeps the ctor hooks, so views 3 and 4 never reach the engine.
    if (g_patched)
        Log("Quad: builder patch still on; engine hooks stay enabled");
    else
        hooks::DisableAll();
    Guard("Shutdown (state)", [&] {
        std::lock_guard lock(g_m);
        RestoreLocked();
        clones::Shutdown();
        sunfx::Shutdown();
        taaviews::Shutdown();
        windscreen::Shutdown();
        mvrpass::Shutdown();
        shots::Cancel();
        g_shotFrame = false;
        g_skip = false;
        ClearGroups();
        FreeRetiredSets();
        g_adds.clear();
        g_frameSkip = g_userOuter = false;
        g_autoOuter[0] = 0;
        g_noComposeRun = 0;
        g_skipLeakLogged = false;
        g_gazeOk = g_gazeFrozen = false;
        g_window = Window{};
        g_haveGood = g_lost = g_benchWindow = false;
        g_lostLogs = 0;
        g_gen = 0;
        g_graph = Graph{};
        g_began = g_ended = 0;
        for (Run& r : g_run) r = Run{};
        g_st = g_tot = Stats{};
        g_frameNo = 0;
        g_firstFocusMs = -1;
        g_detailLeft = 3;
        g_lastSubmit[0] = g_lastSubmit[1] = nullptr;
        for (bool& b : g_outLogged) b = false;
        g_focus = Focus{};
        g_cull = Cull{};
        ReleaseCopies();
        if (g_composer.release) g_composer.release();
        g_rightLogged = g_cloneSubmitLogged = false;
        for (auto& s : g_noCompose) s[0] = 0;
    });
}

}  // namespace qvfr::quad
