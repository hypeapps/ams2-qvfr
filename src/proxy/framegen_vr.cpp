// Frame generation 2x on the OpenVR path: see framegen_vr.h. Ported from the OpenXR path (framegen.cpp), whose picture
// and pacing parts come from Sim-QVFR (src/layer/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "framegen_vr.h"

#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "clones.h"
#include "common.h"
#include "compose.h"
#include "diag.h"
#include "fps_hud.h"
#include "framegen.h"
#include "framegen_auto.h"
#include "framegen_capture.h"
#include "framegen_inputs.h"
#include "framegen_pace.h"
#include "framegen_share.h"
#include "framegen_timer.h"
#include "framegen_warp.h"
#include "modern_vr.h"

namespace qvfr::framegen::ovr {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kPoses = vr::k_unMaxTrackedDeviceCount;
constexpr int kImages = 3;            // per eye: the one shown, the one due next, the one the game draws
constexpr int kImagesMax = 4;         // when the game is held for one too long
constexpr int kReadyFrames = 3;       // frames in a row with vectors before 2x starts
constexpr int kMissingFrames = 30;    // frames in a row without before it stops
constexpr int kTellFrames = 600;      // frames without vectors before the player is told
constexpr int kDrawFailLimit = 3;     // generated frames in a row that could not be drawn
constexpr float kRecentreM = 0.5f;    // a head that moved this far in a frame: the tracking space changed
constexpr float kDriftM = 0.1f;       // the head moves on by less in a few refreshes
constexpr double kPickShare = 0.4;    // of a refresh: how long a due frame that is not finished yet is waited for
constexpr int kImageWaitMs = 2000;    // the game for an image to copy its eye into
constexpr int kStopMs = 3000;         // the presenter, when it stops
constexpr int kDisplaySlots = 2;      // WaitGetPoses returns before the refresh whose next one shows the frame
constexpr size_t kPendingMax = 8;
constexpr int kErrorLogs = 10;
constexpr double kShortWindowS = 5;

// An eye's image of a frame of the game, on both devices.
struct Image {
    fgshare::Texture tex;
};
using ImagePtr = std::shared_ptr<Image>;

// A frame of the game, handed to the presenter.
struct Frame {
    uint64_t done = 0;  // the game device's value once it is copied
    Pace::Frame at;
    int64_t stepNs = 0;  // the game's time between the start of the frame before and this one's
    ImagePtr image[2];
    const float* bounds[2] = {};  // into `bound`, or null
    float bound[2][4] = {};
    int colourSpace = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // the images are read and drawn in
    float pose[12] = {};                       // the HMD's, as the game drew the frame
    bool posed = false;
    // What the generated frames are made from, on our device.
    bool moves = false, flow = false, sharp = true, head = false;
    fgwarp::EyeSource eye[2];
    int views = -1;  // the copies of its vectors (Session::views)
    // The presenter's.
    int64_t ready = 0;  // the slot it was finished in before it was due, 0: not before
    float moved = 0;    // how far the image last sent was moved on
};
using FramePtr = std::shared_ptr<Frame>;

struct Stats {
    uint64_t refreshes = 0, lost = 0, gaps = 0;
    uint64_t asIs = 0, moved = 0, again = 0, unfocused = 0;
    uint64_t game = 0, late = 0, unseen = 0;
    uint64_t submitErrors = 0, waitErrors = 0;
    double fractions = 0, drifts = 0;
    float driftMax = 0;
    double predictDeg = 0, predictMm = 0;  // our prediction of a refresh's head against SteamVR's
    uint64_t predicted = 0;
    Span drawCpu, drawGpu, submit, interval, held, imageWait;
};

struct Session {
    fgshare::Devices dev;
    void* gameDevice = nullptr;
    std::thread thread;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    // Under g.m; `changed` on a slot, a frame or an image given back, the end.
    std::condition_variable changed;
    bool running = false, quit = false, stuck = false;
    Pace pace;
    std::deque<FramePtr> pending;
    FramePtr current;

    // The game's thread.
    Pace::Frame at;     // the frame the game is in
    int64_t ready = 0;  // the slot it would have been finished in, but for a hold for an image
    int64_t startNs = 0, beforeNs = 0;
    std::vector<ImagePtr> images[2];
    ImagePtr building[2];
    void* source[2] = {};  // the game's textures the eyes were copied from
    bool bounded[2] = {};
    float bound[2][4] = {};
    struct Views {
        fgshare::Texture motion[fginputs::kViews], depth[fginputs::kViews];
    } views[kImages];
    vr::TrackedDevicePose_t render[kPoses] = {}, game[kPoses] = {};  // the game's last, for GetLastPoses
    // Overlays: the game copies, the presenter gives SteamVR the copy.
    struct Overlay {
        vr::IVROverlay* api = nullptr;
        vr::VROverlayHandle_t h = 0;
        fgshare::Texture tex[2];
        int next = 0, pending = -1;
        uint64_t done = 0;  // the game device's value once the pending copy is done
        int type = 0, colourSpace = 0;
    };
    std::vector<Overlay> overlays;
    uint32_t nRender = 0, nGame = 0;

    // The presenter's thread.
    struct HeadAt {  // where SteamVR says the head is in a slot
        int64_t slot = 0;
        float p[3] = {};
    } heads[8];
    // The generated eyes: one each, the next draw comes after the Submit of the last on the same context.
    ComPtr<ID3D11Texture2D> targets[2];
    struct Sent {  // what an eye got last
        ID3D11Texture2D* tex = nullptr;
        bool posed = false;  // without, SteamVR takes the pose of its own refresh
        float pose[12] = {};
        const float* bounds = nullptr;
        float bound[4] = {};
        int colourSpace = 0;
    } sent[2];
    GpuTimer gpu;
    bool warpHeld = false;
    int drawFailsRow = 0, submitLogs = 0, waitLogs = 0;

    ~Session() {
        if (done) CloseHandle(done);
        if (timer) CloseHandle(timer);
    }
    template <class F>
    bool AnyFrame(F&& f) const {
        return (current && f(*current)) || std::any_of(pending.begin(), pending.end(), [&](const FramePtr& p) { return f(*p); });
    }
};
using SessionPtr = std::shared_ptr<Session>;

// An eye of the game's last frame, for the next one's head motion.
struct EyeRecord {
    int64_t time = 0;
    fgwarp::Pose pose;
    float tan[4] = {}, focusTan[4] = {};
};
enum class Input { Ready, Skip, NoImage, NoVectors };  // Skip: this frame only (the first one, a jump)

struct State {
    std::mutex m;
    SessionPtr s;
    bool sharing = true;
    Block shown = Block::Off;
    double windowMs = 0;
    bool windowOn = false;
    Stats stats;
    fgwarp::Stats warp, warpBase;
    // The eyes, read when a presenter starts.
    float tan[2][4] = {};       // left, right, up, down
    float eyeToHead[2][12] = {};
    int origin = 0;
    int64_t periodNs = 0, photonsNs = 0;
    // The picture: the game's thread.
    EyeRecord record[2];
    int64_t realTime = 0;  // the game's last frame
    int readyRow = 0, missingRow = 0;
    Input missing = Input::NoImage;
    bool ready = false, armed = false, misfitLogged = false, halfLogged = false, textureLogged = false;
    // Automatic.
    Automatic automatic;
    // Without generated frames (off, no vectors, a menu) a game under the refresh is shown twice per frame, as SteamVR does
    // with a game that sends its frames itself: shown as they come, the gaps between new frames grow to three refreshes and
    // SteamVR takes the game for hung and fades it out. The same arithmetic as Automatic decides.
    Automatic halving;
    bool halves = false;  // it decides now
    bool halved = true;   // and the game is shown twice per frame
    int belowPercent = 0, headroomPercent = 0;
    int64_t lastEndNs = 0, heldNs = 0;
};
State& g = *new State;  // never destroyed: a thread may outlive the DLL's statics
std::atomic<int> g_framesPerGameFrame{1};
std::atomic<int> g_now{(int)Block::Off};
std::atomic<uint64_t> g_gameTotal{0}, g_shownTotal{0};
std::atomic<bool> g_wantsInputs{false};
std::atomic<bool> g_active{false};     // the OpenVR path has seen a frame
// SteamVR copies every Submit on the device of the first one it got, so the device that submits is chosen at the VR
// session's first Submit and kept until VR_Shutdown.
enum class Route { Undecided, Presenter, Game };
std::atomic<Route> g_route{Route::Undecided};
std::atomic<bool> g_openXr{false};  // OpenComposite: the OpenXR layer's frame generation
std::atomic<bool> g_broken{false};     // the generated frames cannot be drawn
std::atomic<bool> g_abandoned{false};  // a presenter never came back from SteamVR

template <class F>
bool Protect(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
        return true;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g_broken = true;
        Log("ERROR: exception 0x%08lX in frame generation (%s); off until the game restarts", code, where);
        return false;
    }
}

// 3 x 4 row-major affine matrices.
void Multiply(const float (&a)[12], const float (&b)[12], float (&out)[12]) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c)
            out[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + (c == 3 ? a[r * 4 + 3] : 0);
}
fgwarp::Pose PoseOf(const float (&m)[12]) {
    fgwarp::Pose p;
    const float m00 = m[0], m11 = m[5], m22 = m[10], trace = m00 + m11 + m22;
    float q[4];
    if (trace > 0) {
        const float s = std::sqrt(trace + 1) * 2;
        q[3] = s / 4, q[0] = (m[9] - m[6]) / s, q[1] = (m[2] - m[8]) / s, q[2] = (m[4] - m[1]) / s;
    } else if (m00 > m11 && m00 > m22) {
        const float s = std::sqrt(1 + m00 - m11 - m22) * 2;
        q[3] = (m[9] - m[6]) / s, q[0] = s / 4, q[1] = (m[1] + m[4]) / s, q[2] = (m[2] + m[8]) / s;
    } else if (m11 > m22) {
        const float s = std::sqrt(1 + m11 - m00 - m22) * 2;
        q[3] = (m[2] - m[8]) / s, q[0] = (m[1] + m[4]) / s, q[1] = s / 4, q[2] = (m[6] + m[9]) / s;
    } else {
        const float s = std::sqrt(1 + m22 - m00 - m11) * 2;
        q[3] = (m[4] - m[1]) / s, q[0] = (m[2] + m[8]) / s, q[1] = (m[6] + m[9]) / s, q[2] = s / 4;
    }
    std::copy(q, q + 4, p.q);
    p.p[0] = m[3], p.p[1] = m[7], p.p[2] = m[11];
    return p;
}
void MatrixOf(const vr::HmdMatrix34_t& from, float (&to)[12]) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c) to[r * 4 + c] = from.m[r][c];
}

// ---------------------------------------------------------------- the log

void LogStats(const char* why, bool always = false) {
    const double now = NowMs();
    const double sec = (now - g.windowMs) / 1000.0;
    if (sec < kShortWindowS && !always) return;
    g.windowMs = now;
    const bool on = std::exchange(g.windowOn, false);
    const Stats s = std::exchange(g.stats, Stats{});
    const fgwarp::Stats w = g.warp, b = std::exchange(g.warpBase, g.warp);
    const Automatic::Time t = g.automatic.TakeTime();
    if (!s.refreshes) return;
    using U = unsigned long long;
    Log("Frame generation (OpenVR), %s, %.1f s%s: %llu refreshes: %llu showed a frame of the game in its place (%.1f/s), "
        "%llu one moved on (%.1f/s), %llu nothing new, %llu were lost (%.2f%%), %llu without focus; gaps over %lld "
        "refreshes %llu",
        on ? "2x" : "own rate", sec, why, (U)s.refreshes, (U)s.asIs, s.asIs / sec, (U)s.moved, s.moved / sec, (U)s.again,
        (U)s.lost, 100.0 * (double)s.lost / (double)s.refreshes, (U)s.unfocused, (long long)Pace::kStallSlots, (U)s.gaps);
    Log("Frame generation (OpenVR), the game: %llu frames (%.1f/s), %llu after their place, %llu never seen; shown %d "
        "refreshes after their start; interval %.2f / %.2f ms, held to its pace %.2f / %.2f, for an image %.2f / %.2f "
        "(average / longest)",
        (U)s.game, s.game / sec, (U)s.late, (U)s.unseen, g.s ? g.s->pace.Lead() : 0, s.interval.Average(),
        Ms(s.interval.max), s.held.Average(), Ms(s.held.max), s.imageWait.Average(), Ms(s.imageWait.max));
    Log("Frame generation (OpenVR), the presenter: a generated frame takes %.2f / %.2f ms on the GPU, %.2f / %.2f on the "
        "CPU, Submit of both eyes %.2f / %.2f ms; Submit errors %llu, WaitGetPoses errors %llu; the head predicted for a "
        "refresh against SteamVR's: %.3f deg, %.2f mm (average of %llu)",
        s.drawGpu.Average(), Ms(s.drawGpu.max), s.drawCpu.Average(), Ms(s.drawCpu.max), s.submit.Average(),
        Ms(s.submit.max), (U)s.submitErrors, (U)s.waitErrors, s.predicted ? s.predictDeg / (double)s.predicted : 0.0,
        s.predicted ? s.predictMm / (double)s.predicted : 0.0, (U)s.predicted);
    if (s.moved)
        Log("Frame generation (OpenVR) picture: moved along the vectors by %.3f of their span on average, the head by %.2f / "
            "%.2f mm (average / longest); eyes with focus's own vectors %llu (%llu read at the eye's density), with "
            "optical flow %llu, checked against the frame before %llu, failed %llu of %llu; textures %.1f MB",
            s.fractions / (double)s.moved, 1000 * s.drifts / (double)s.moved, 1000 * s.driftMax,
            (U)(w.withFocus - b.withFocus), (U)(w.focusReduced - b.focusReduced), (U)(w.withFlow - b.withFlow),
            (U)(w.checked - b.checked),
            (U)(w.failed - b.failed), (U)(w.drawn + w.failed - b.drawn - b.failed), (double)w.bytes / 1048576.0);
    if (Cfg().framegenMode == FramegenMode::Auto && t.twoXSeconds + t.fullSeconds > 0)
        Log("Frame generation (OpenVR), automatic: %.1f s at 2x, %.1f s at the full rate, %d changes", t.twoXSeconds,
            t.fullSeconds, t.switches);
}

void MaybeLogStats() {
    const int interval = Cfg().statsIntervalS;
    if (interval > 0 && NowMs() - g.windowMs >= interval * 1000.0) LogStats("");
}

void Show(Block b) {
    if (b == g.shown) return;
    LogStats(" (until the change)");
    g.shown = b;
    Log("Frame generation (OpenVR): %s", BlockText(b));
    if (Cfg().framegenMode != FramegenMode::Off && b != Block::Starting && b != Block::NoImage && b != Block::FullRate)
        diag::Set("Frame generation", BlockText(b));
}

// ---------------------------------------------------------------- the conditions

void ConfigureAutomatic() {
    const Config& c = Cfg();
    if (g.belowPercent == c.framegenBelowPercent && g.headroomPercent == c.framegenHeadroomPercent) return;
    g.belowPercent = c.framegenBelowPercent;
    g.headroomPercent = c.framegenHeadroomPercent;
    g.automatic.belowShare = g.belowPercent / 100.0;
    g.automatic.headroomShare = g.headroomPercent / 100.0;
    g.automatic.SettingsChanged();
}

Guards Conditions() {
    Guards c;
    c.wanted = Cfg().framegenMode != FramegenMode::Off;
    if (!c.wanted) return c;
    c.stopped = g_diagDisabled.load();
    c.failed = g_abandoned || !modern::HasCompositor() || !modern::HasSystem();
    c.warps = Cfg().FramegenWarps();
    c.broken = g_broken;
    c.quadViews = Cfg().quadMode == QuadMode::Quad;
    c.sharing = g.sharing;
    c.own = g_route != Route::Game;
    c.started = g.realTime != 0;
    c.image = g.ready || g.missing != Input::NoImage;
    c.vectors = g.ready;
    ConfigureAutomatic();
    c.fullRate = Cfg().framegenMode == FramegenMode::Auto && g.automatic.Now() == Automatic::Mode::Full;
    return c;
}

// The presenter runs in these.
bool Runs(Block b) {
    return b == Block::None || b == Block::Starting || b == Block::NoImage || b == Block::NoVectors ||
           b == Block::FullRate;
}

// Before a frame of the game. Under g.m.
Block Settle() {
    if (g.windowMs == 0) g.windowMs = NowMs();
    const Block b = Decide(Conditions());
    g_now = (int)b;
    Show(b);
    g.armed = b == Block::None;
    g.halves = g.s && !g.armed && b != Block::FullRate;
    g.windowOn |= g.armed;
    g_framesPerGameFrame = g.armed || (g.halves && g.halved) ? 2 : 1;
    const bool inputs = Runs(b) && Cfg().FramegenWarps() && g.s;
    if (g_wantsInputs.exchange(inputs) && !inputs) {
        g.ready = false;
        g.readyRow = g.missingRow = 0;
        g.missing = Input::NoImage;
        for (EyeRecord& r : g.record) r = EyeRecord{};
        if (g.s)
            for (Session::Views& v : g.s->views) v = Session::Views{};
    }
    MaybeLogStats();
    return b;
}

void FeedAutomatic(int64_t now, int64_t period) {
    const int64_t last = std::exchange(g.lastEndNs, now), held = std::exchange(g.heldNs, 0);
    if (last && now - last <= Pace::kStallSlots * period) g.stats.interval.Add(now - last);
    if (!last) return;
    const int64_t interval = now - last, cpu = std::max<int64_t>(0, interval - held), gpu = (int64_t)(GameGpuMs() * 1e6);
    if (g.halves && g.halving.Frame(now, period, interval, cpu, gpu).happened) {
        g.halved = g.halving.Now() == Automatic::Mode::TwoX;
        Log("Frame generation (OpenVR): without generated frames the game's frames are shown %s",
            g.halved ? "twice each (the game is under the refresh)" : "as they come (the game holds the refresh)");
    }
    if (Cfg().framegenMode != FramegenMode::Auto || !g.ready) return;
    const Automatic::Switch s = g.automatic.Frame(now, period, interval, cpu, gpu);
    if (!s.happened) return;
    if (s.to == Automatic::Mode::Full)
        Log("Frame generation (OpenVR), automatic: to the full rate: the game needs %.2f ms on the CPU and %.2f ms on the "
            "GPU (90%% of its frames), under %.2f ms",
            s.cpuMs, s.gpuMs, Ms(g.automatic.ReturnNeedNs()));
    else
        Log("Frame generation (OpenVR), automatic: to 2x: the game held %.0f%% of the refresh, under %d%%",
            100 * s.delivered, g.belowPercent);
}

// ---------------------------------------------------------------- the picture, on the game's thread

bool CopyView(Session& s, int slot, int view, const fginputs::View& from, const float (&tan)[4], const float (&prevTan)[4],
              fgwarp::ViewSource& to) {
    fgshare::Texture* const copies[2] = {&s.views[slot].motion[view], &s.views[slot].depth[view]};
    ID3D11ShaderResourceView* const sources[2] = {from.motion, from.depth};
    const DXGI_FORMAT formats[2] = {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT};
    for (int i = 0; i < 2; ++i) {
        fgshare::Texture& t = *copies[i];
        if ((!t.game || t.w != from.width || t.h != from.height) &&
            !s.dev.Make(from.width, from.height, formats[i], false, t))
            return false;
        ComPtr<ID3D11Resource> source;
        sources[i]->GetResource(&source);
        s.dev.GameWaits(t.read);
        s.dev.GameContext()->CopyResource(t.game.Get(), source.Get());
    }
    to.motion = copies[0]->srv;
    to.depth = copies[1]->srv;
    to.w = from.width;
    to.h = from.height;
    for (int i = 0; i < 2; ++i) {
        to.depthTerms[i] = (float)from.depthTerms[i];
        to.jitter[i] = from.jitter[i];
    }
    std::copy(tan, tan + 4, to.tan);
    std::copy(prevTan, prevTan + 4, to.prevTan);
    to.headInVectors = !from.headRemoved && !PoseFrozen();
    return true;
}

bool Full(const float* b) { return !b || (b[0] == 0 && b[1] == 0 && b[2] == 1 && b[3] == 1); }

// One eye of the game's frame: the composed image, the views' vectors, this frame's pose and the one before's.
Input TakeEye(Session& s, int e, const compose::Composed& image, Frame& out) {
    const compose::Layout& l = image.layout;
    const fgshare::Texture& tex = out.image[e]->tex;
    if (image.image != s.source[e] || tex.w != l.gridW || tex.h != l.gridH || !Full(out.bounds[e]) || !out.posed) {
        if (!std::exchange(g.misfitLogged, true))
            Log("Frame generation (OpenVR): the eye sent (%u x %u, %s bounds, %s pose) is not the composed one (%u x %u, "
                "%s): no generated frames",
                tex.w, tex.h, Full(out.bounds[e]) ? "full" : "partial", out.posed ? "a" : "no", l.gridW, l.gridH,
                image.image == s.source[e] ? "the same texture" : "another texture");
        return Input::NoImage;
    }
    float eye[12];
    Multiply(out.pose, g.eyeToHead[e], eye);
    EyeRecord now;
    now.time = out.at.time;
    now.pose = PoseOf(eye);
    const float(&tan)[4] = g.tan[e];
    std::copy(tan, tan + 4, now.tan);
    const float perX = (tan[1] - tan[0]) / l.gridW, perY = (tan[2] - tan[3]) / l.gridH;
    now.focusTan[0] = tan[0] + perX * l.x0;
    now.focusTan[1] = tan[0] + perX * (l.x0 + l.focusW);
    now.focusTan[2] = tan[2] - perY * l.y0;
    now.focusTan[3] = tan[2] - perY * (l.y0 + l.focusH);
    const EyeRecord before = std::exchange(g.record[e], now);

    fginputs::View outer, focus;
    if (!fginputs::Get(e, outer) || !outer.fresh) return Input::NoVectors;
    if (!before.time || before.time != g.realTime) return Input::Skip;
    const float d[3] = {now.pose.p[0] - before.pose.p[0], now.pose.p[1] - before.pose.p[1],
                        now.pose.p[2] - before.pose.p[2]};
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > kRecentreM * kRecentreM) return Input::Skip;
    if (out.views < 0) return Input::Skip;

    fgwarp::EyeSource& to = out.eye[e];
    to.colour = tex.ours;
    to.w = l.gridW;
    to.h = l.gridH;
    std::copy(tan, tan + 4, to.tan);
    to.pose = now.pose;
    to.before = before.pose;
    to.time = now.time;
    to.beforeTime = before.time;
    if (!CopyView(s, out.views, e, outer, now.tan, before.tan, to.outer)) return Input::Skip;
    to.hasFocus = fginputs::Get(2 + e, focus) && focus.fresh &&
                  CopyView(s, out.views, 2 + e, focus, now.focusTan, before.focusTan, to.focus);
    const float edge = l.legacyEdge ? l.featherPx : l.smoothen * ((float)l.focusW - 2 * l.marginPx);
    to.feather = l.focusW ? (l.marginPx + edge) / (float)l.focusW : 0;
    return Input::Ready;
}

void TakePicture(Session& s, Frame& out) {
    Input input = Input::NoImage;
    compose::Composed image[2];
    if (compose::TakeLast(0, image[0]) & compose::TakeLast(1, image[1])) {
        const Input eye[2] = {TakeEye(s, 0, image[0], out), TakeEye(s, 1, image[1], out)};
        input = std::max(eye[0], eye[1]);
    }
    if (input == Input::Ready) {
        out.moves = g.armed;
        g.missingRow = 0;
        if (++g.readyRow >= kReadyFrames) g.ready = true;
        return;
    }
    if (input == Input::Skip) return;
    g.readyRow = 0;
    g.missing = input;
    if (++g.missingRow >= kMissingFrames) g.ready = false;
    if (g.missingRow == kTellFrames && input == Input::NoVectors)
        diag::Report(diag::Level::Warning, "framegen-vectors",
                     "Frame generation is on, but the game makes no motion vectors. They need its TAA (DLAA, DLSS and FSR "
                     "use it too); with MSAA there are none. The game runs at its own rate.");
}

// An image of the eye that no frame uses, for a texture like `d`. Under the lock; may wait for the presenter.
ImagePtr TakeImage(Session& s, int e, const D3D11_TEXTURE2D_DESC& d, std::unique_lock<std::mutex>& lock) {
    std::vector<ImagePtr>& pool = s.images[e];
    const DXGI_FORMAT family = fgshare::TypelessOf(d.Format);
    if (!pool.empty() && (pool[0]->tex.w != d.Width || pool[0]->tex.h != d.Height ||
                          fgshare::TypelessOf(pool[0]->tex.format) != family))
        pool.clear();  // the frames keep theirs
    const auto make = [&]() -> ImagePtr {
        auto i = std::make_shared<Image>();
        if (!s.dev.Make(d.Width, d.Height, d.Format, true, i->tex)) return nullptr;
        pool.push_back(i);
        return i;
    };
    const auto unused = [&]() -> ImagePtr {
        for (const ImagePtr& i : pool)
            if (i.use_count() == 1) return i;
        return nullptr;
    };
    if (ImagePtr i = unused()) return i;
    if (pool.size() < kImages) return make();
    const int64_t from = ClockNs();
    ImagePtr got;
    s.changed.wait_for(lock, std::chrono::milliseconds(kImageWaitMs), [&] { return !s.running || (got = unused()); });
    const int64_t held = ClockNs() - from;
    g.heldNs += held;
    g.stats.imageWait.Add(held);
    if (got) return got;
    if (pool.size() < kImagesMax) return make();
    return pool[0];
}

// ---------------------------------------------------------------- the presenter's thread

// Set on the timer, or at once without one.
void Until(Session& s, int64_t ns, HANDLE event) {
    const int64_t left = ns - ClockNs();
    if (left <= 0 || !s.timer) return;
    LARGE_INTEGER due;
    due.QuadPart = -left / 100;
    if (!SetWaitableTimer(s.timer, &due, 0, nullptr, nullptr, FALSE)) return;
    const HANDLE both[2] = {event, s.timer};
    WaitForMultipleObjects(2, both, FALSE, 50);
}

// The slot's frame: the newest one that is finished and due. One due now gets until `limitNs` to finish. True: another
// one than in the slot before.
bool Pick(Session& s, int64_t slot, int64_t limitNs) {
    bool first = true;
    for (;;) {
        std::unique_lock lock(g.m);
        const uint64_t done = s.dev.GameDone();
        int take = -1;
        uint64_t unfinished = 0;
        for (int i = 0; i < (int)s.pending.size(); ++i) {
            Frame& f = *s.pending[i];
            if (f.done > done) {
                if (f.at.due <= slot) unfinished = f.done;
                continue;
            }
            if (first && !f.ready && f.at.due > slot) f.ready = slot;
            if (f.at.due <= slot) take = i;
        }
        first = false;
        if (unfinished && ClockNs() < limitNs && s.dev.GameEvent(unfinished, s.done)) {
            lock.unlock();
            Until(s, limitNs, s.done);
            continue;
        }
        if (take < 0) return false;
        s.current = s.pending[take];
        s.pending.erase(s.pending.begin(), s.pending.begin() + take + 1);
        const Frame& f = *s.current;
        s.pace.Shown(f.at, f.ready ? f.ready : slot);
        g.stats.unseen += (uint64_t)take;
        g.stats.late += slot > f.at.due;
        s.changed.notify_all();
        return true;
    }
}

void CaptureStep(ID3D11DeviceContext* c) {
    const std::filesystem::path file = TakeCapture();
    if (!file.empty() && fgcapture::Start(file)) Log("Frame generation: saving frames to %s", Narrow(file.filename()).c_str());
    bool saved = false;
    if (!fgcapture::Active() || !fgcapture::Step(c, saved)) return;
    Log(saved ? "Frame generation: frames saved for the replay" : "ERROR: frame generation: the frames could not be saved");
    hud::ShowNotice(saved ? L"Frames saved" : L"Frames not saved", 2000);
}

void PrepareMoves(Session& s, const Frame& f) {
    Protect("picture", [&] {
        ID3D11DeviceContext* c = s.dev.OursContext();
        fgwarp::SetLog([](const char* line) { Log("%s", line); });
        s.warpHeld = true;
        if (!fgwarp::Ready(c)) return;
        fgwarp::UseFlow(f.flow);
        fgwarp::UseSharp(f.sharp);
        for (int e = 0; e < 2; ++e) fgwarp::Prepare(c, e, f.eye[e], f.format);
    });
}

void SendAsIs(Session& s, Frame& f) {
    for (int e = 0; e < 2; ++e) {
        Session::Sent& to = s.sent[e];
        to.tex = f.image[e]->tex.ours.Get();
        to.posed = f.posed;
        std::copy(f.pose, f.pose + 12, to.pose);
        to.bounds = f.bounds[e] ? to.bound : nullptr;
        if (f.bounds[e]) std::copy(f.bound[e], f.bound[e] + 4, to.bound);
        to.colourSpace = f.colourSpace;
    }
    f.moved = 0;
}

// How far the head moved from the frame's own slot to this one (the tracking space).
bool Drift(const Session& s, const Frame& f, int64_t slot, float (&drift)[3]) {
    const Session::HeadAt &now = s.heads[slot % std::size(s.heads)], &then = s.heads[f.at.due % std::size(s.heads)];
    if (!f.head || now.slot != slot || then.slot != f.at.due) return false;
    for (int i = 0; i < 3; ++i) drift[i] = now.p[i] - then.p[i];
    return drift[0] * drift[0] + drift[1] * drift[1] + drift[2] * drift[2] < kDriftM * kDriftM;
}

// The frame moved on by `fraction` of its vectors' span, the head by `drift`. False: not drawn.
bool SendMoved(Session& s, Frame& f, float fraction, const float (&drift)[3]) {
    bool ok = false;
    Protect("picture", [&] {
        ID3D11DeviceContext* c = s.dev.OursContext();
        int drawn = 0;
        for (int e = 0; e < 2; ++e) {
            ComPtr<ID3D11Texture2D>& target = s.targets[e];
            D3D11_TEXTURE2D_DESC have{};
            if (target) target->GetDesc(&have);
            if (!target || have.Width != f.eye[e].w || have.Height != f.eye[e].h ||
                have.Format != fgshare::TypelessOf(f.format)) {
                target.Reset();
                D3D11_TEXTURE2D_DESC d{};
                d.Width = f.eye[e].w;
                d.Height = f.eye[e].h;
                d.MipLevels = d.ArraySize = 1;
                d.Format = fgshare::TypelessOf(f.format);
                d.SampleDesc.Count = 1;
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                if (FAILED(s.dev.Ours()->CreateTexture2D(&d, nullptr, &target))) continue;
                fgwarp::ForgetViews();
            }
            float m[9];
            fgwarp::PoseMatrix(f.eye[e].pose, m);
            for (int k = 0; k < 3; ++k) f.eye[e].drift[k] = m[k] * drift[0] + m[3 + k] * drift[1] + m[6 + k] * drift[2];
            if (!fgwarp::Draw(c, e, f.eye[e], target.Get(), f.format, fraction)) continue;
            ++drawn;
            if (e == 0 && fgcapture::Active()) fgcapture::Take(c, f.eye[e], target.Get(), f.format, fraction);
        }
        ok = drawn == 2;
        CaptureStep(c);
    });
    if (!ok) {
        if (++s.drawFailsRow >= kDrawFailLimit && !g_broken) {
            g_broken = true;
            Log("ERROR: frame generation: %d generated frames in a row could not be drawn; off until the game restarts",
                s.drawFailsRow);
        }
        return false;
    }
    s.drawFailsRow = 0;
    for (int e = 0; e < 2; ++e) {
        Session::Sent& to = s.sent[e];
        to.tex = s.targets[e].Get();
        to.posed = true;
        std::copy(f.pose, f.pose + 12, to.pose);
        to.pose[3] += drift[0], to.pose[7] += drift[1], to.pose[11] += drift[2];
        to.bounds = f.bounds[e] ? to.bound : nullptr;
        if (f.bounds[e]) std::copy(f.bound[e], f.bound[e] + 4, to.bound);
        to.colourSpace = f.colourSpace;
    }
    f.moved = fraction;
    return true;
}

// The overlays' new textures, to SteamVR from our device, once the game's copy is done: a wait on the GPU would hold the
// presenter's frame behind the game's whole frame.
void GiveOverlays(Session& s) {
    std::lock_guard lock(g.m);
    std::vector<fgshare::Texture*> given;
    const uint64_t done = s.dev.GameDone();
    for (Session::Overlay& o : s.overlays) {
        if (o.pending < 0 || o.done > done) continue;
        vr::Texture_t t{o.tex[o.pending].ours.Get(), (vr::EGraphicsAPIConvention)o.type, (vr::EColorSpace)o.colourSpace};
        {
            std::lock_guard api(modern::CompositorLock());
            o.api->SetOverlayTexture(o.h, &t);
        }
        given.push_back(&o.tex[o.pending]);
        o.pending = -1;
    }
    if (given.empty()) return;
    const uint64_t value = s.dev.OursSignal();
    for (fgshare::Texture* t : given) t->read = value;
}

// Our prediction of the head for a refresh against the one SteamVR gave the presenter for it.
void Calibrate(const vr::TrackedDevicePose_t& got, int64_t display, int64_t now) {
    if (!got.bPoseIsValid) return;
    vr::TrackedDevicePose_t ours{};
    if (!modern::PredictPoses(g.origin, (float)((double)(display - now) / 1e9), &ours, 1) || !ours.bPoseIsValid) return;
    const auto& a = got.mDeviceToAbsoluteTracking.m;
    const auto& b = ours.mDeviceToAbsoluteTracking.m;
    double trace = 0;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) trace += a[r][c] * b[r][c];
    const double deg = std::acos(std::clamp((trace - 1) / 2, -1.0, 1.0)) * 57.29577951;
    const double mm = 1000 * std::sqrt((a[0][3] - b[0][3]) * (a[0][3] - b[0][3]) + (a[1][3] - b[1][3]) * (a[1][3] - b[1][3]) +
                                       (a[2][3] - b[2][3]) * (a[2][3] - b[2][3]));
    std::lock_guard lock(g.m);
    g.stats.predictDeg += deg;
    g.stats.predictMm += mm;
    ++g.stats.predicted;
}

// One refresh: the frame for the slot SteamVR began, sent.
void Refresh(Session& s, const vr::TrackedDevicePose_t& head, int64_t display, int64_t begunNs, bool focused) {
    int64_t slot, period;
    {
        std::lock_guard lock(g.m);
        const Pace::Slot& now = s.pace.Tick(display, g.periodNs);
        slot = now.index;
        period = s.pace.Period();
        if (now.spanned > Pace::kStallSlots) {
            ++g.stats.gaps;
        } else {
            g.stats.refreshes += (uint64_t)now.spanned;
            g.stats.lost += (uint64_t)(now.spanned - 1);
        }
        s.changed.notify_all();  // the game may start its next frame
    }
    if (head.bPoseIsValid) {
        Session::HeadAt& h = s.heads[slot % std::size(s.heads)];
        h.slot = slot;
        for (int i = 0; i < 3; ++i) h.p[i] = head.mDeviceToAbsoluteTracking.m[i][3];
    }
    Calibrate(head, display, begunNs);
    const bool taken = Pick(s, slot, begunNs + (int64_t)(kPickShare * (double)period));
    FramePtr f;
    {
        std::lock_guard lock(g.m);
        f = s.current;
    }
    if (s.warpHeld && !g_wantsInputs) {
        s.warpHeld = false;
        Protect("release", [] {
            fgcapture::Cancel();
            fgwarp::Release();
        });
    }

    ID3D11DeviceContext* c = s.dev.OursContext();
    const int64_t from = ClockNs();
    bool fresh = false, moved = false, sent = false;
    float fraction = 0, driftM = 0;
    int errors[2] = {};
    int64_t submitNs = 0;
    if (f && focused) {
        const bool moves = f->moves && g_wantsInputs && !g_broken;
        const int64_t past = slot - f->at.due;
        if (taken && moves) PrepareMoves(s, *f);
        if (moves && past > 0) {
            fraction = MoveOn(past, f->at.due - f->at.before, period, f->stepNs);
            if (fraction > f->moved) {
                s.gpu.Begin(s.dev.Ours(), c);
                float drift[3] = {};
                if (!Drift(s, *f, slot, drift)) drift[0] = drift[1] = drift[2] = 0;
                driftM = std::hypot(drift[0], drift[1], drift[2]);
                fresh = moved = SendMoved(s, *f, fraction, drift);
                s.gpu.End(c);
                if (!moved) SendAsIs(s, *f);
            }
        } else if (taken || f->moved != 0) {
            SendAsIs(s, *f);
        }
        fresh |= taken;
        const int64_t at = ClockNs();
        for (int e = 0; e < 2; ++e) {
            const Session::Sent& t = s.sent[e];
            if (t.tex) errors[e] = modern::SubmitEye(e, t.tex, t.colourSpace, t.bounds, t.posed ? t.pose : nullptr);
        }
        submitNs = ClockNs() - at;
        sent = s.sent[0].tex && s.sent[1].tex;
        if ((errors[0] || errors[1]) && s.submitLogs++ < kErrorLogs)
            Log("Frame generation (OpenVR): Submit errors %d, %d", errors[0], errors[1]);
    }
    const uint64_t value = s.dev.OursSignal();
    const int64_t drawnNs = ClockNs();

    double gpuMs = -1;
    const bool timed = s.gpu.Take(c, gpuMs) && gpuMs >= 0;
    std::lock_guard lock(g.m);
    if (f) {
        for (const ImagePtr& i : f->image)
            if (i) i->tex.read = value;
        if (f->views >= 0)
            for (int v = 0; v < fginputs::kViews; ++v)
                s.views[f->views].motion[v].read = s.views[f->views].depth[v].read = value;
    }
    f = nullptr;
    s.changed.notify_all();  // images of a frame gone are free
    Stats& st = g.stats;
    const bool failed = errors[0] || errors[1];
    if (!focused) {
        ++st.unfocused;
    } else if (failed) {
        ++st.submitErrors;
    } else if (moved) {
        ++st.moved;
        st.fractions += fraction;
        st.drifts += driftM;
        st.driftMax = std::max(st.driftMax, driftM);
    } else if (sent) {
        ++(fresh ? st.asIs : st.again);
    }
    g_shownTotal += fresh && sent && !failed;
    if (sent) st.submit.Add(submitNs);
    if (moved) st.drawCpu.Add(drawnNs - from);
    if (timed) st.drawGpu.Add((int64_t)(gpuMs * 1e6));
    g.warp = fgwarp::GetStats();
}

void Present(SessionPtr held) {
    Session& s = *held;
    SetThreadDescription(GetCurrentThread(), L"QVFR frame generation");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const clones::RawScope ours;  // the mod's hooks leave this thread's drawing alone
    vr::TrackedDevicePose_t render[kPoses];
    int64_t periodNs, photonsNs;
    {
        std::lock_guard lock(g.m);
        periodNs = g.periodNs;
        photonsNs = g.photonsNs;
    }
    for (;;) {
        {
            std::lock_guard lock(g.m);
            if (s.quit) break;
        }
        std::memset(render, 0, sizeof(render));
        const int err = modern::WaitPoses(render, kPoses);
        const int64_t now = ClockNs();
        double since = 0;
        uint64_t vsync = 0;
        // The refresh this frame is shown in: the one after the next vsync.
        const int64_t display = modern::SinceVsync(since, vsync)
                                    ? now - (int64_t)(since * 1e9) + kDisplaySlots * periodNs + photonsNs
                                    : now + kDisplaySlots * periodNs;
        if (err) {
            {
                std::lock_guard lock(g.m);
                ++g.stats.waitErrors;
            }
            if (s.waitLogs++ < kErrorLogs) Log("Frame generation (OpenVR): WaitGetPoses error %d", err);
            // Without focus (the dashboard) it returns at once: the refreshes go on without SteamVR's pace.
            Sleep((DWORD)std::max<int64_t>(1, periodNs / 1'000'000));
        }
        Protect("overlays", [&] { GiveOverlays(s); });
        Refresh(s, render[vr::k_unTrackedDeviceIndex_Hmd], display, now, err == 0);
    }
    std::lock_guard lock(g.m);
    s.running = false;
    s.changed.notify_all();
}

// No call of the presenter's is in SteamVR afterwards. One that never comes back must not hang the game: the presenter is
// left behind and frame generation stays off.
void Stop(const SessionPtr& s, const char* where) {
    {
        std::lock_guard lock(g.m);
        s->quit = true;
        s->changed.notify_all();
    }
    if (!s->thread.joinable()) return;
    const bool ended = WaitForSingleObject((HANDLE)s->thread.native_handle(), kStopMs) == WAIT_OBJECT_0;
    if (ended) {
        s->thread.join();
        return;
    }
    s->thread.detach();
    s->stuck = true;
    g_abandoned = true;
    new SessionPtr(s);  // left to the thread that is still in SteamVR
    Log("ERROR: frame generation: SteamVR did not give WaitGetPoses back at %s; off until the game restarts", where);
}

// The presenter gone; the game calls SteamVR itself from its next frame on.
void End(const SessionPtr& s, const char* where) {
    Stop(s, where);
    if (!s->stuck)
        Protect("release", [] {
            fgcapture::Cancel();
            fgwarp::Release();
        });
    std::lock_guard lock(g.m);
    LogStats(where, true);
    Log("Frame generation (OpenVR): the presenter stopped%s", where);
    if (!s->stuck) {
        s->pending.clear();
        s->current = nullptr;
        for (auto& pool : s->images) pool.clear();
        for (auto& b : s->building) b = nullptr;
        for (Session::Views& v : s->views) v = Session::Views{};
        for (auto& t : s->targets) t.Reset();
        s->overlays.clear();
    }
    g.warp = g.warpBase = fgwarp::Stats{};
    g.armed = g.ready = g.misfitLogged = false;
    g.readyRow = g.missingRow = 0;
    g.missing = Input::NoImage;
    for (EyeRecord& r : g.record) r = EyeRecord{};
    g.realTime = 0;
    g.lastEndNs = g.heldNs = 0;
    g_framesPerGameFrame = 1;
    g_wantsInputs = false;
}

// A presenter on a device of ours beside the game's. Null: logged.
SessionPtr Start(void* gameDevice) {
    auto s = std::make_shared<Session>();
    const char* why = "";
    if (!s->dev.Open(static_cast<ID3D11Device*>(gameDevice), why)) {
        Log("Frame generation (OpenVR): no device of its own: %s", why);
        std::lock_guard lock(g.m);
        g.sharing = false;
        return nullptr;
    }
    s->gameDevice = gameDevice;
    const float hz = modern::DisplayHz();
    const float photons = modern::VsyncToPhotonsS();
    {
        std::lock_guard lock(g.m);
        g.periodNs = (int64_t)(1e9 / (hz > 1 ? hz : 90.0f));
        g.photonsNs = (int64_t)(photons * 1e9);
        g.origin = modern::TrackingSpace();
        for (int e = 0; e < 2; ++e) {
            float l = 0, r = 0, t = 0, b = 0;
            modern::ProjectionRaw(e, l, r, t, b);
            const float tan[4] = {l, r, -t, -b};
            std::copy(tan, tan + 4, g.tan[e]);
            modern::EyeToHead(e, g.eyeToHead[e]);
        }
        s->running = true;
    }
    s->thread = std::thread(Present, s);
    Log("Frame generation (OpenVR): the presenter runs on a device of its own (%.2f Hz, vsync to photons %.2f ms, tracking "
        "space %d)",
        hz, photons * 1000, g.origin);
    return s;
}

SessionPtr Own() {
    std::lock_guard lock(g.m);
    return g.s;
}

// At the VR session's first Submit: the presenter for the rest of it, or the game itself.
void Choose(const vr::Texture_t* tex) {
    if (g_openXr) {
        g_route = Route::Game;
        return;
    }
    Guards c;
    {
        std::lock_guard lock(g.m);
        c = Conditions();
    }
    const Block b = framegen::Decide(c);
    ID3D11Device* device = nullptr;
    if (tex && tex->eType == vr::API_DirectX && tex->handle) static_cast<ID3D11Texture2D*>(tex->handle)->GetDevice(&device);
    SessionPtr s;
    if (device && Runs(b)) s = Start(device);
    if (device) device->Release();  // only its identity is kept
    std::lock_guard lock(g.m);
    g.s = s;
    g_route = s ? Route::Presenter : Route::Game;
    if (!s && Cfg().framegenMode != FramegenMode::Off)
        Log("Frame generation (OpenVR): the game sends its frames itself in this VR session (%s)", BlockText(b));
}

}  // namespace

// ---------------------------------------------------------------- the game's calls

bool WaitGetPoses(vr::TrackedDevicePose_t* render, uint32_t nRender, vr::TrackedDevicePose_t* game, uint32_t nGame,
                  vr::EVRCompositorError& err) {
    const Route route = g_route;
    if (route == Route::Undecided || (route == Route::Game && Cfg().framegenMode == FramegenMode::Off && !g_active))
        return false;  // the first frame of the VR session is SteamVR's own
    g_active = true;
    std::unique_lock lock(g.m);
    Settle();
    const SessionPtr s = g.s;
    if (route == Route::Game || !s) return false;
    const int every = g_framesPerGameFrame;
    const int64_t from = ClockNs();
    s->changed.wait(lock, [&] { return !s->running || s->pace.Ready(every); });
    if (!s->running) return false;
    s->at = s->pace.Start(every);
    s->ready = 0;
    s->beforeNs = std::exchange(s->startNs, ClockNs());
    g.heldNs += s->startNs - from;
    g.stats.held.Add(s->startNs - from);
    const int64_t due = s->at.time;
    const int origin = g.origin;
    lock.unlock();
    const float ahead = (float)std::max(0.0, (double)(due - ClockNs()) / 1e9);
    if (render && nRender) modern::PredictPoses(origin, ahead, render, nRender);
    if (game && nGame) modern::PredictPoses(origin, 0, game, nGame);
    err = vr::VRCompositorError_None;
    return true;
}

void NotePoses(const vr::TrackedDevicePose_t* render, uint32_t nRender, const vr::TrackedDevicePose_t* game,
               uint32_t nGame) {
    const SessionPtr s = Own();
    if (!s) return;
    std::lock_guard lock(g.m);
    s->nRender = render ? std::min(nRender, kPoses) : 0;
    s->nGame = game ? std::min(nGame, kPoses) : 0;
    if (s->nRender) std::copy(render, render + s->nRender, s->render);
    if (s->nGame) std::copy(game, game + s->nGame, s->game);
}

bool Submit(vr::EVREye eye, const vr::Texture_t* tex, const vr::VRTextureBounds_t* bounds, vr::EVRCompositorError& err) {
    if (g_route == Route::Undecided) Choose(tex);
    if (g_route != Route::Presenter) return false;
    const SessionPtr s = Own();
    if (!s) return false;
    err = vr::VRCompositorError_None;
    auto* source = tex && tex->eType == vr::API_DirectX ? static_cast<ID3D11Texture2D*>(tex->handle) : nullptr;
    D3D11_TEXTURE2D_DESC d{};
    if (source) source->GetDesc(&d);
    if (!source || d.SampleDesc.Count != 1 || d.ArraySize != 1) {
        if (!std::exchange(g.textureLogged, true))
            Log("Frame generation (OpenVR): an eye the presenter cannot copy (type %d, %u samples, %u slices)",
                tex ? (int)tex->eType : -1, d.SampleDesc.Count, d.ArraySize);
        err = vr::VRCompositorError_InvalidTexture;
        return true;
    }
    const int e = eye == vr::Eye_Right ? 1 : 0;
    ImagePtr image;
    {
        std::unique_lock lock(g.m);
        image = TakeImage(*s, e, d, lock);
    }
    if (!image) {
        err = (vr::EVRCompositorError)1;  // RequestFailed in later versions
        return true;
    }
    {
        const clones::RawScope ours;
        s->dev.GameWaits(image->tex.read);
        s->dev.GameContext()->CopyResource(image->tex.game.Get(), source);
    }
    s->building[e] = image;
    s->source[e] = source;
    s->bounded[e] = bounds != nullptr;
    if (bounds) s->bound[e][0] = bounds->uMin, s->bound[e][1] = bounds->vMin, s->bound[e][2] = bounds->uMax,
                s->bound[e][3] = bounds->vMax;
    if (e == 0) {
        std::lock_guard lock(g.m);
        g.halfLogged = false;
        return true;
    }
    if (!s->building[0]) {
        if (!std::exchange(g.halfLogged, true)) Log("Frame generation (OpenVR): a right eye without a left one");
        return true;
    }

    // The frame is complete.
    const auto f = std::make_shared<Frame>();
    f->at = s->at;
    f->stepNs = s->beforeNs > 0 ? s->startNs - s->beforeNs : 0;
    f->flow = Cfg().framegenFlow;
    f->sharp = Cfg().framegenSharp;
    f->head = Cfg().framegenHead && !PoseFrozen();
    f->colourSpace = (int)tex->eColorSpace;
    f->format = compose::ViewFormat(d.Format);
    for (int k = 0; k < 2; ++k) {
        f->image[k] = std::exchange(s->building[k], nullptr);
        std::copy(s->bound[k], s->bound[k] + 4, f->bound[k]);
        f->bounds[k] = s->bounded[k] ? f->bound[k] : nullptr;
    }
    {
        std::lock_guard lock(g.m);
        if (s->nRender && s->render[vr::k_unTrackedDeviceIndex_Hmd].bPoseIsValid) {
            MatrixOf(s->render[vr::k_unTrackedDeviceIndex_Hmd].mDeviceToAbsoluteTracking, f->pose);
            f->posed = true;
        }
        for (int k = 0; k < kImages && f->views < 0; ++k)
            if (!s->AnyFrame([&](const Frame& o) { return o.views == k; })) f->views = k;
    }
    {
        const clones::RawScope ours;
        if (g_wantsInputs && !g_broken) Protect("inputs", [&] { TakePicture(*s, *f); });
        f->done = s->dev.GameSignal();
    }
    if (!f->moves) f->views = -1;
    ++g_gameTotal;

    std::lock_guard lock(g.m);
    g.realTime = f->at.time;
    if (s->ready && s->pace.Now().index < f->at.due) f->ready = s->pace.Now().index;
    ++g.stats.game;
    FeedAutomatic(ClockNs(), s->pace.Period());
    s->pending.push_back(f);
    if (s->pending.size() > kPendingMax) {
        s->pending.pop_front();
        ++g.stats.unseen;
    }
    return true;
}

bool LastPoses(vr::TrackedDevicePose_t* render, uint32_t nRender, vr::TrackedDevicePose_t* game, uint32_t nGame,
               vr::EVRCompositorError& err) {
    const SessionPtr s = Own();
    if (!s) return false;
    std::lock_guard lock(g.m);
    if (render) std::copy(s->render, s->render + std::min(nRender, s->nRender), render);
    if (game) std::copy(s->game, s->game + std::min(nGame, s->nGame), game);
    err = vr::VRCompositorError_None;
    return true;
}

bool Handoff() { return Own() != nullptr; }

void NotePath(bool openXr) { g_openXr = openXr; }

bool OverlayTexture(vr::IVROverlay* overlay, vr::VROverlayHandle_t h, const vr::Texture_t* tex, vr::EVROverlayError& err) {
    if (g_route == Route::Undecided) Choose(tex);
    if (g_route != Route::Presenter) return false;
    const SessionPtr s = Own();
    if (!s || !overlay) return false;
    err = vr::VROverlayError_None;
    auto* source = tex && tex->eType == vr::API_DirectX ? static_cast<ID3D11Texture2D*>(tex->handle) : nullptr;
    D3D11_TEXTURE2D_DESC d{};
    if (source) source->GetDesc(&d);
    if (!source || d.SampleDesc.Count != 1 || d.ArraySize != 1 || d.MipLevels != 1) {
        if (!std::exchange(g.textureLogged, true))
            Log("Frame generation (OpenVR): an overlay texture the presenter cannot copy (type %d, %u samples, %u slices, "
                "%u mips)",
                tex ? (int)tex->eType : -1, d.SampleDesc.Count, d.ArraySize, d.MipLevels);
        err = vr::VROverlayError_InvalidTexture;
        return true;
    }
    std::lock_guard lock(g.m);
    auto it = std::find_if(s->overlays.begin(), s->overlays.end(), [&](const Session::Overlay& o) { return o.h == h; });
    if (it == s->overlays.end()) {
        s->overlays.push_back({});
        it = s->overlays.end() - 1;
        it->h = h;
    }
    Session::Overlay& o = *it;
    o.api = overlay;
    o.type = (int)tex->eType;
    o.colourSpace = (int)tex->eColorSpace;
    const int i = o.pending >= 0 ? o.pending : o.next;
    fgshare::Texture& to = o.tex[i];
    if ((!to.game || to.w != d.Width || to.h != d.Height || fgshare::TypelessOf(to.format) != fgshare::TypelessOf(d.Format)) &&
        !s->dev.Make(d.Width, d.Height, d.Format, true, to)) {
        err = vr::VROverlayError_InvalidTexture;
        return true;
    }
    const clones::RawScope ours;
    s->dev.GameWaits(to.read);
    s->dev.GameContext()->CopyResource(to.game.Get(), source);
    o.done = s->dev.GameSignal();
    o.pending = i;
    o.next = i ^ 1;
    return true;
}

void Shutdown() {
    SessionPtr s;
    {
        std::lock_guard lock(g.m);
        s = std::exchange(g.s, nullptr);
    }
    if (s) End(s, " (VR_Shutdown)");
    g_route = Route::Undecided;
    g_active = false;
}

int FramesPerGameFrame() { return g_framesPerGameFrame.load(); }

void Totals(uint64_t& game, uint64_t& shown) {
    game = g_gameTotal.load();
    shown = g_shownTotal.load();
}

bool WantsInputs() { return g_wantsInputs.load(); }

bool Active() { return g_active.load(); }

int NowBlock() { return g_now.load(); }

}  // namespace qvfr::framegen::ovr
