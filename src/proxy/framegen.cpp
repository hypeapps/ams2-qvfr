// Frame generation 2x on the OpenXR path: see framegen.h. The pacing is framegen_pacer.h, the picture framegen_warp.h,
// Automatic framegen_auto.h; here are the worker for the early wait, the copy of the game's last frame and what its
// picture is made from, the conditions and the log.
//
// The worker, SleepUntil, the copy of the layers and what the warp is given are ported from Sim-QVFR
// (src/layer/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "framegen.h"

#include <windows.h>

#include <d3d11.h>
#ifndef XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D11
#endif
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "clones.h"
#include "common.h"
#include "compose.h"
#include "diag.h"
#include "fps_hud.h"
#include "framegen_auto.h"
#include "framegen_capture.h"
#include "framegen_inputs.h"
#include "framegen_pacer.h"
#include "framegen_warp.h"
#include "gpu.h"

namespace qvfr::framegen {

namespace {

int64_t ClockNs() {
    static const int64_t frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart / frequency * 1'000'000'000 + t.QuadPart % frequency * 1'000'000'000 / frequency;
}

// A high-resolution timer for all but the last millisecond, then a spin.
void SleepUntil(int64_t untilNs) {
    static const HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;) {
        const int64_t left = untilNs - ClockNs();
        if (left <= 0) return;
        if (left > 1'500'000 && timer) {
            LARGE_INTEGER due;
            due.QuadPart = -(left - 1'000'000) / 100;  // relative, in 100 ns
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer, 50);
                continue;
            }
        }
        YieldProcessor();
    }
}

// The runtime's xrWaitFrame for the slot between, on a thread of ours. No lock is held across it.
class EarlyWait {
public:
    void Start(PFN_xrWaitFrame wait, XrSession session) {
        std::lock_guard lock(m_);
        if (!thread_.joinable()) {
            quit_ = false;
            thread_ = std::thread([this] { Run(); });
        }
        wait_ = wait;
        session_ = session;
        requested_ = true;
        done_ = false;
        cv_.notify_all();
    }
    // False: it has not returned within `limitMs` (< 0: no limit).
    bool Join(XrFrameState& state, XrResult& result, int64_t& returnedNs, int limitMs) {
        std::unique_lock lock(m_);
        if (limitMs < 0)
            cv_.wait(lock, [this] { return done_; });
        else if (!cv_.wait_for(lock, std::chrono::milliseconds(limitMs), [this] { return done_; }))
            return false;
        done_ = false;
        state = state_;
        result = result_;
        returnedNs = returnedNs_;
        return true;
    }
    void Stop() {
        {
            std::lock_guard lock(m_);
            quit_ = true;
            cv_.notify_all();
        }
        if (thread_.joinable()) thread_.join();
    }

private:
    void Run() {
        SetThreadDescription(GetCurrentThread(), L"QVFR frame generation wait");
        std::unique_lock lock(m_);
        for (;;) {
            cv_.wait(lock, [this] { return quit_ || requested_; });
            if (!requested_) return;
            requested_ = false;
            const PFN_xrWaitFrame wait = wait_;
            const XrSession session = session_;
            lock.unlock();
            XrFrameState s{XR_TYPE_FRAME_STATE};
            const XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};
            const XrResult r = wait(session, &info, &s);
            const int64_t now = ClockNs();
            lock.lock();
            state_ = s;
            result_ = r;
            returnedNs_ = now;
            done_ = true;
            cv_.notify_all();
        }
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::thread thread_;
    PFN_xrWaitFrame wait_ = nullptr;
    XrSession session_ = XR_NULL_HANDLE;
    bool quit_ = false, requested_ = false, done_ = false;
    XrFrameState state_{XR_TYPE_FRAME_STATE};
    XrResult result_ = XR_SUCCESS;
    int64_t returnedNs_ = 0;
};

// The game's last frame: its layers as the runtime got them. Chained structures describe the game's own frame and are
// not carried.
struct Kept {
    struct Layer {
        XrCompositionLayerProjection projection{};
        std::vector<XrCompositionLayerProjectionView> views;
        XrCompositionLayerQuad quad{};
        bool isQuad = false;
    };
    XrFrameEndInfo info{};
    std::vector<Layer> layers;
    std::vector<const XrCompositionLayerBaseHeader*> headers;

    // False: a layer of a type OpenComposite does not send; the frame is not shown again.
    bool Copy(const XrFrameEndInfo& from) {
        info = from;
        info.next = nullptr;
        layers.resize(from.layerCount);
        headers.clear();
        for (uint32_t i = 0; i < from.layerCount; ++i) {
            const XrCompositionLayerBaseHeader* src = from.layers[i];
            Layer& l = layers[i];
            if (src && src->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                l.isQuad = false;
                l.projection = *reinterpret_cast<const XrCompositionLayerProjection*>(src);
                l.projection.next = nullptr;
                l.views.assign(l.projection.views, l.projection.views + l.projection.viewCount);
                for (auto& v : l.views) v.next = nullptr;
                l.projection.views = l.views.data();
                headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&l.projection));
            } else if (src && src->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                l.isQuad = true;
                l.quad = *reinterpret_cast<const XrCompositionLayerQuad*>(src);
                l.quad.next = nullptr;
                headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&l.quad));
            } else {
                return false;
            }
        }
        info.layers = headers.data();
        return true;
    }
    bool Uses(XrSwapchain chain) const {
        return std::any_of(layers.begin(), layers.end(), [&](const Layer& l) {
            if (l.isQuad) return l.quad.subImage.swapchain == chain;
            return std::any_of(l.views.begin(), l.views.end(), [&](auto& v) { return v.subImage.swapchain == chain; });
        });
    }
    bool Uses(XrSpace space) const {
        return std::any_of(layers.begin(), layers.end(), [&](const Layer& l) {
            return (l.isQuad ? l.quad.space : l.projection.space) == space;
        });
    }
};

// A swapchain OpenComposite made: the generated eyes go into its next image.
struct Chain {
    XrSwapchain h = XR_NULL_HANDLE;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;
    bool drawable = false;
    std::vector<ID3D11Texture2D*> images;  // the runtime's; asked for at the first generated frame
};

// What the generated eyes are made from: the game's last frame.
struct Picture {
    bool valid = false;
    fgwarp::EyeSource eye[2];
    XrSwapchain chain[2] = {};
};
// An eye of the last frame the runtime took, for the next one's head motion.
struct EyeRecord {
    XrTime time = 0;
    XrSpace space = XR_NULL_HANDLE;
    fgwarp::Pose pose;
    float tan[4] = {}, focusTan[4] = {};
};
enum class Input { Ready, Skip, NoImage, NoVectors };  // Skip: this frame only (the first one, a jump)

constexpr int kReadyFrames = 3;       // frames in a row with vectors before 2x starts
constexpr int kMissingFrames = 30;    // frames in a row without before it stops
constexpr int kTellFrames = 600;      // frames without vectors before the player is told
constexpr int kDrawFailLimit = 3;     // generated frames in a row that could not be drawn
constexpr int kImageTries = 4;        // x 500 ms for a swapchain image
constexpr float kRecentreM = 0.5f;    // a head that moved this far in a frame: the tracking space changed
constexpr int kDrainLimitMs = 2000;       // the early wait at the session's end (it returns within a refresh or two)
constexpr int kSameThreadAgain = 100;     // frames on one thread before 2x starts again after one on two threads
constexpr int kThreadLogs = 8, kMissLogs = 20, kErrorLogs = 10;

struct State {
    std::mutex m;  // everything below; the game's thread holds it through its xrWaitFrame
    Api api;
    Pacer pacer{ClockNs};
    EarlyWait early;
    Kept kept;
    XrSession session = XR_NULL_HANDLE;
    bool armed = false;
    bool abandoned = false;  // an early wait never returned: the worker is stuck, off for good
    Block shown = Block::Off;
    // The threads of the game's current frame and of the last logged one.
    DWORD waitThread = 0, beginThread = 0;
    DWORD loggedThreads[3] = {};
    int threadLogs = 0;
    int sameThreadFrames = 0;
    bool otherThreadSeen = false;
    // Other mods in the process, looked up once a second.
    double modulesAtMs = -1e9;
    bool vectorXr = false, simQvfr = false;
    double windowMs = 0;       // the start of the log's window
    bool windowOn = false;     // 2x was on in it
    int missLogs = 0, errorLogs = 0;
    bool firstLogged = false;
    // The picture.
    std::vector<Chain> chains;
    Picture picture;
    EyeRecord record[2];
    XrTime realTime = 0;  // the last frame the runtime took from the game
    int64_t beginNs = 0, previousBeginNs = 0;  // the starts of the game's last two frames
    int readyRow = 0, missingRow = 0;
    Input missing = Input::NoImage;
    bool ready = false, poseFrozen = false, misfitLogged = false;
    int drawFailsRow = 0;
    bool broken = false, warpHeld = false;
    // Since the last log line.
    uint64_t moved = 0, shownAgain = 0, late = 0;
    double fractionSum = 0, drawCpuMs = 0;
    fgwarp::Stats warpBase;
    // Automatic.
    Automatic automatic;
    int belowPercent = 0, headroomPercent = 0;
    int64_t lastEndNs = 0, heldNs = 0;  // the game's last xrEndFrame, and what it was held since
};
State& g = *new State;  // never destroyed: the worker may outlive the DLL's statics
std::atomic<int> g_framesPerGameFrame{1};
std::atomic<Block> g_now{Block::Off};
std::atomic<uint64_t> g_realTotal{0}, g_insertedTotal{0};
std::atomic<bool> g_wantsInputs{false};
std::atomic<double> g_gpuMs{0};

double Ms(int64_t ns) { return (double)ns / 1e6; }

void LogPicture() {
    const fgwarp::Stats s = fgwarp::GetStats();
    if (const uint64_t n = g.moved) {
        Log("Frame generation picture: %llu frames moved along the vectors by %.3f of their span on average (%llu after a "
            "late frame), %llu shown again as they were; eyes with focus's own vectors %llu, with optical flow %llu, checked "
            "against the frame before %llu, failed %llu of %llu; %.2f ms on the CPU; textures %.1f MB",
            (unsigned long long)n, g.fractionSum / (double)n, (unsigned long long)g.late, (unsigned long long)g.shownAgain,
            (unsigned long long)(s.withFocus - g.warpBase.withFocus),
            (unsigned long long)(s.withFlow - g.warpBase.withFlow), (unsigned long long)(s.checked - g.warpBase.checked), (unsigned long long)(s.failed - g.warpBase.failed),
            (unsigned long long)(s.drawn + s.failed - g.warpBase.drawn - g.warpBase.failed), g.drawCpuMs / (double)n,
            s.bytes / 1048576.0);
    }
    g.warpBase = s;
    g.moved = g.shownAgain = g.late = 0;
    g.fractionSum = g.drawCpuMs = 0;
    const Automatic::Time t = g.automatic.TakeTime();
    if (Cfg().framegenMode == FramegenMode::Auto && t.twoXSeconds + t.fullSeconds > 0)
        Log("Frame generation, automatic: %.1f s at 2x, %.1f s at the full rate, %d changes", t.twoXSeconds, t.fullSeconds,
            t.switches);
}

void LogStats(const char* why) {
    const double now = NowMs();
    const double sec = (now - g.windowMs) / 1000.0;
    g.windowMs = now;
    const bool on = std::exchange(g.windowOn, false);
    const Pacer::Stats s = g.pacer.Take();
    LogPicture();
    if ((!on && !Cfg().testKey) || sec <= 0 || !(s.real + s.inserted)) return;
    using U = unsigned long long;
    Log("Frame generation, %s, %.1f s%s: %llu refreshes, %llu frames taken by the runtime: %llu of the game (%.1f/s) + "
        "%llu inserted (%.1f/s); refreshes without a frame %llu (%.2f%%), gaps over %lld refreshes (loading) %llu",
        on ? "2x" : "off", sec, why, (U)s.refreshes, (U)(s.real + s.inserted), (U)s.real, s.real / sec, (U)s.inserted,
        s.inserted / sec, (U)s.empty, s.refreshes ? 100.0 * s.empty / s.refreshes : 0.0, (long long)Pacer::kGapPeriods,
        (U)s.gaps);
    if (!on) return;
    auto avg = [](const Pacer::Span& p) { return p.count ? Ms(p.sum) / (double)p.count : 0.0; };
    Log("Frame generation slots: missed %llu (game too slow), passed through %llu, the early wait given to the game "
        "%llu, frames not repeatable %llu; waits on the worker %llu; runtime errors on inserted frames: xrWaitFrame %llu, "
        "xrBeginFrame %llu, xrEndFrame %llu; frames discarded by the runtime %llu",
        (U)s.missed, (U)s.passThrough, (U)s.joined, (U)s.notKept, (U)s.early, (U)s.waitErrors, (U)s.beginErrors,
        (U)s.endErrors, (U)s.discarded);
    Log("Frame generation times (ms, average / longest): the game's frame interval %.2f / %.2f; its thread held for the "
        "inserted slot's wait %.2f / %.2f, inserted frame begun after that wait returned %.2f / %.2f (over 1 ms: %llu), "
        "xrBeginFrame %.2f / %.2f, xrEndFrame %.2f / %.2f, then the game's wait %.2f / %.2f; held to a missed slot's "
        "wake-up %llu times %.2f / %.2f",
        avg(s.interval), Ms(s.interval.max), avg(s.firstWait), Ms(s.firstWait.max), avg(s.lateBy), Ms(s.lateBy.max),
        (U)s.late, avg(s.begin), Ms(s.begin.max), avg(s.end), Ms(s.end.max), avg(s.gameWait), Ms(s.gameWait.max),
        (U)s.throttled.count, avg(s.throttled), Ms(s.throttled.max));
}

void MaybeLogStats() {
    const int interval = Cfg().statsIntervalS;
    if (interval > 0 && NowMs() - g.windowMs >= interval * 1000.0) LogStats("");
}

void Show(Block b) {
    if (b == g.shown) return;
    LogStats(" (until the change)");
    g.shown = b;
    if (b == Block::None) g.missLogs = g.errorLogs = 0;
    Log("Frame generation: %s", BlockText(b));
    // The lasting states for the settings app's Status page, not every menu and change of Automatic.
    if (Cfg().framegenMode != FramegenMode::Off && b != Block::Starting && b != Block::NoImage && b != Block::FullRate)
        diag::Set("Frame generation", BlockText(b));
}

bool RepeatMode() { return Cfg().framegenMode == FramegenMode::Repeat; }

// The settings of Automatic, live.
void ConfigureAutomatic() {
    const Config& c = Cfg();
    if (g.belowPercent == c.framegenBelowPercent && g.headroomPercent == c.framegenHeadroomPercent) return;
    g.belowPercent = c.framegenBelowPercent;
    g.headroomPercent = c.framegenHeadroomPercent;
    g.automatic.belowShare = g.belowPercent / 100.0;
    g.automatic.headroomShare = g.headroomPercent / 100.0;
    g.automatic.SettingsChanged();
}

Block Decided() {
    Guards c;
    c.wanted = Cfg().framegenMode != FramegenMode::Off;
    c.warps = Cfg().FramegenWarps();
    c.broken = g.broken;
    c.quadViews = Cfg().quadMode == QuadMode::Quad;
    c.image = g.ready || g.missing != Input::NoImage;
    c.vectors = g.ready;
    ConfigureAutomatic();
    c.fullRate = Cfg().framegenMode == FramegenMode::Auto && g.automatic.Now() == Automatic::Mode::Full;
    if (c.wanted && NowMs() - g.modulesAtMs >= 1000) {
        g.modulesAtMs = NowMs();
        g.vectorXr = GetModuleHandleW(L"XR_APILAYER_DIENERTECH_VECTORXR.dll") != nullptr;
        g.simQvfr = GetModuleHandleW(L"sim-qvfr.dll") != nullptr;
    }
    c.vectorXr = g.vectorXr;
    c.simQvfr = g.simQvfr;
    c.stopped = g_diagDisabled.load();
    c.started = g.sameThreadFrames > 0 || g.otherThreadSeen;
    c.sameThread = g.sameThreadFrames >= (g.otherThreadSeen ? kSameThreadAgain : 1);
    c.failed = g.abandoned || g.pacer.GaveUp();
    return Decide(c);
}

// ---------------------------------------------------------------- the picture

template <class F>
bool Protect(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
        return true;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        g.broken = true;
        Log("ERROR: exception 0x%08lX in frame generation (%s); off until the game restarts", code, where);
        return false;
    }
}

Chain* ChainOf(XrSwapchain h) {
    for (Chain& c : g.chains)
        if (c.h == h) return &c;
    return nullptr;
}

void SetView(const fginputs::View& from, const float (&tan)[4], const float (&prevTan)[4], fgwarp::ViewSource& to) {
    to.motion = from.motion;
    to.depth = from.depth;
    to.w = from.width;
    to.h = from.height;
    for (int i = 0; i < 2; ++i) {
        to.depthTerms[i] = (float)from.depthTerms[i];
        to.jitter[i] = from.jitter[i];
    }
    std::copy(tan, tan + 4, to.tan);
    std::copy(prevTan, prevTan + 4, to.prevTan);
    to.headInVectors = !from.headRemoved && !g.poseFrozen;
}

// One eye of the game's frame: the composed image, the views' vectors, this frame's pose and the one before's.
Input TakeEye(int e, const XrCompositionLayerProjection& layer, const compose::Composed& image, XrTime time,
              Picture& out) {
    const XrCompositionLayerProjectionView& v = layer.views[e];
    const compose::Layout& l = image.layout;
    const Chain* chain = ChainOf(v.subImage.swapchain);
    const XrRect2Di& r = v.subImage.imageRect;
    if (!chain || !chain->drawable || v.subImage.imageArrayIndex || r.offset.x || r.offset.y ||
        r.extent.width != (int32_t)l.gridW || r.extent.height != (int32_t)l.gridH || chain->width != l.gridW ||
        chain->height != l.gridH) {
        if (!std::exchange(g.misfitLogged, true))
            Log("Frame generation: the composed eye (%u x %u) does not fit its swapchain (%s, %u x %u, shown %d x %d from "
                "(%d, %d), slice %u): no generated frames", l.gridW, l.gridH, !chain ? "unknown" : chain->drawable ? "drawable"
                : "not drawable", chain ? chain->width : 0, chain ? chain->height : 0, r.extent.width, r.extent.height,
                r.offset.x, r.offset.y, v.subImage.imageArrayIndex);
        return Input::NoImage;
    }
    EyeRecord now;
    now.time = time;
    now.space = layer.space;
    const XrQuaternionf& q = v.pose.orientation;
    const XrVector3f& p = v.pose.position;
    now.pose = {{q.x, q.y, q.z, q.w}, {p.x, p.y, p.z}};
    const float tan[4] = {std::tan(v.fov.angleLeft), std::tan(v.fov.angleRight), std::tan(v.fov.angleUp),
                          std::tan(v.fov.angleDown)};
    std::copy(tan, tan + 4, now.tan);
    const float perX = (tan[1] - tan[0]) / l.gridW, perY = (tan[2] - tan[3]) / l.gridH;
    now.focusTan[0] = tan[0] + perX * l.x0;
    now.focusTan[1] = tan[0] + perX * (l.x0 + l.focusW);
    now.focusTan[2] = tan[2] - perY * l.y0;
    now.focusTan[3] = tan[2] - perY * (l.y0 + l.focusH);
    const EyeRecord before = std::exchange(g.record[e], now);

    fginputs::View outer, focus;
    if (!fginputs::Get(e, outer) || !outer.fresh) return Input::NoVectors;
    if (!before.time || before.time != g.realTime || before.space != now.space) return Input::Skip;
    const float d[3] = {now.pose.p[0] - before.pose.p[0], now.pose.p[1] - before.pose.p[1],
                        now.pose.p[2] - before.pose.p[2]};
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > kRecentreM * kRecentreM) return Input::Skip;

    fgwarp::EyeSource& s = out.eye[e];
    out.chain[e] = chain->h;
    s.colour = image.image;
    s.w = l.gridW;
    s.h = l.gridH;
    std::copy(tan, tan + 4, s.tan);
    s.pose = now.pose;
    s.before = before.pose;
    s.time = time;
    s.beforeTime = before.time;
    SetView(outer, now.tan, before.tan, s.outer);
    s.hasFocus = fginputs::Get(2 + e, focus) && focus.fresh;
    if (s.hasFocus) SetView(focus, now.focusTan, before.focusTan, s.focus);
    const float edge = l.legacyEdge ? l.featherPx : l.smoothen * ((float)l.focusW - 2 * l.marginPx);
    s.feather = l.focusW ? (l.marginPx + edge) / (float)l.focusW : 0;
    return Input::Ready;
}

// After the game's xrEndFrame: the generated frame's picture, if this frame has what it takes.
void TakePicture(const XrFrameEndInfo& info) {
    g.picture = Picture{};
    Input input = Input::NoImage;
    compose::Composed image[2];
    const bool composed = compose::TakeLast(0, image[0]) & compose::TakeLast(1, image[1]);
    for (uint32_t i = 0; composed && i < info.layerCount; ++i) {
        const XrCompositionLayerBaseHeader* l = info.layers[i];
        if (!l || l->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        const auto& layer = *reinterpret_cast<const XrCompositionLayerProjection*>(l);
        if (layer.viewCount != 2) break;
        Picture p;
        const Input eye[2] = {TakeEye(0, layer, image[0], info.displayTime, p),
                              TakeEye(1, layer, image[1], info.displayTime, p)};
        input = std::max(eye[0], eye[1]);
        if (input == Input::Ready) {
            p.valid = true;
            g.picture = std::move(p);
        }
        break;
    }
    if (input == Input::Ready) {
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

bool ImagesOf(Chain& c) {
    if (!c.images.empty()) return true;
    uint32_t n = 0;
    if (XR_FAILED(g.api.images(c.h, 0, &n, nullptr)) || !n) return false;
    std::vector<XrSwapchainImageD3D11KHR> im(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_FAILED(g.api.images(c.h, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data())))) return false;
    for (const auto& i : im) c.images.push_back(i.texture);
    return true;
}

// One eye moved on into its swapchain's next image. An image taken from the swapchain always gets a picture, since the
// runtime shows the last released one: without a warp the game's frame as it was.
bool DrawEye(ID3D11DeviceContext* c, int e, float fraction) {
    Chain* chain = ChainOf(g.picture.chain[e]);
    if (!chain || !ImagesOf(*chain)) return false;
    const XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t index = 0;
    if (XR_FAILED(g.api.acquire(chain->h, &ai, &index))) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 500'000'000;
    XrResult w = XR_TIMEOUT_EXPIRED;
    for (int i = 0; i < kImageTries && w == XR_TIMEOUT_EXPIRED; ++i) w = g.api.waitImage(chain->h, &wi);
    bool ok = w == XR_SUCCESS && index < chain->images.size();
    if (ok) {
        ID3D11Texture2D* target = chain->images[index];
        ok = fgwarp::Draw(c, e, g.picture.eye[e], target, chain->format, fraction);
        if (!ok) c->CopySubresourceRegion(target, 0, 0, 0, 0, g.picture.eye[e].colour.Get(), 0, nullptr);
        if (ok && e == 0 && fgcapture::Active()) fgcapture::Take(c, g.picture.eye[e], target, chain->format, fraction);
    }
    const XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    return XR_SUCCEEDED(g.api.release(chain->h, &ri)) && ok;
}

// The inserted frame's eyes, for its display time: before its xrBeginFrame, which may hold until the slot.
void DrawInserted(XrTime displayTime) {
    if (RepeatMode()) return;
    if (!g.picture.valid || g.broken) {
        ++g.shownAgain;
        return;
    }
    const double from = NowMs();
    bool ok = false;
    const int64_t past = displayTime - g.realTime, period = g.pacer.Period();
    const int64_t step = g.previousBeginNs > 0 ? g.beginNs - g.previousBeginNs : 0;
    const bool late = period > 0 && past > period + period / 2;
    const float fraction = late ? fgwarp::FractionLate(past, step) : fgwarp::Fraction(past, step);
    Protect("picture", [&] {
        ID3D11DeviceContext* c = gpu::Context();
        fgwarp::SetLog([](const char* line) { Log("%s", line); });
        g.warpHeld = true;
        if (!c || !fgwarp::Ready(c)) return;
        clones::RawScope ours;
        gpu::SpanBegin(gpu::FgWarp);
        fgwarp::UseFlow(Cfg().framegenFlow);
        for (int e = 0; e < 2; ++e)
            if (const Chain* chain = ChainOf(g.picture.chain[e])) fgwarp::Prepare(c, e, g.picture.eye[e], chain->format);
        const bool left = DrawEye(c, 0, fraction);
        ok = DrawEye(c, 1, fraction) && left;
        gpu::SpanEnd(gpu::FgWarp);
        bool saved = false;
        if (fgcapture::Active() && fgcapture::Step(c, saved)) {
            Log(saved ? "Frame generation: frames saved for the replay" : "ERROR: frame generation: the frames could not be saved");
            hud::ShowNotice(saved ? L"Frames saved" : L"Frames not saved", 2000);
        }
        c->Flush();  // the GPU draws while this thread waits for the slot
    });
    g.drawCpuMs += NowMs() - from;
    if (ok) {
        g.drawFailsRow = 0;
        ++g.moved;
        g.late += late;
        g.fractionSum += fraction;
        return;
    }
    ++g.shownAgain;
    if (++g.drawFailsRow < kDrawFailLimit || g.broken) return;
    g.broken = true;
    Log("ERROR: frame generation: %d generated frames in a row could not be drawn; off until the game restarts",
        g.drawFailsRow);
}

// The warp's resources and the picture go when frame generation cannot run.
void LetGo() {
    g.picture = Picture{};
    g.ready = false;
    g.readyRow = g.missingRow = 0;
    g.missing = Input::NoImage;
    for (EyeRecord& r : g.record) r = EyeRecord{};
    if (std::exchange(g.warpHeld, false))
        Protect("release", [] {
            fgcapture::Cancel();
            fgwarp::Release();
        });
}

// A frame of the game for Automatic: what it needs, without the time it was held.
void FeedAutomatic(int64_t now) {
    const int64_t last = std::exchange(g.lastEndNs, now), held = std::exchange(g.heldNs, 0);
    if (Cfg().framegenMode != FramegenMode::Auto || !g.ready || !last) return;
    const int64_t interval = now - last;
    const Automatic::Switch s =
        g.automatic.Frame(now, g.pacer.Period(), interval, std::max<int64_t>(0, interval - held), (int64_t)(g_gpuMs * 1e6));
    if (!s.happened) return;
    if (s.to == Automatic::Mode::Full)
        Log("Frame generation, automatic: to the full rate: the game needs %.2f ms on the CPU and %.2f ms on the GPU (90%% "
            "of its frames), under %.2f ms", s.cpuMs, s.gpuMs, Ms(g.automatic.ReturnNeedNs()));
    else
        Log("Frame generation, automatic: to 2x: the game held %.0f%% of the refresh, under %d%%", 100 * s.delivered,
            g.belowPercent);
}

XrResult EndInserted(XrSession session, XrTime displayTime) {
    g.kept.info.displayTime = displayTime;
    const XrResult r = g.api.end(session, &g.kept.info);
    if (XR_FAILED(r)) {
        if (g.errorLogs++ < kErrorLogs) Log("Frame generation: the runtime refused an inserted frame: %d", (int)r);
    } else if (!g.firstLogged) {
        g.firstLogged = true;
        Log("Frame generation: first inserted frame (%u layers, result %d)", g.kept.info.layerCount, (int)r);
    }
    return r;
}

// `info`: the game's own, for its own wait.
Pacer::Runtime RuntimeFor(XrSession session, const XrFrameWaitInfo* info) {
    Pacer::Runtime rt;
    rt.wait = [session, info](XrFrameState& s) { return g.api.wait(session, info, &s); };
    rt.prepare = DrawInserted;
    rt.begin = [session] {
        const XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
        return g.api.begin(session, &bi);
    };
    rt.endInserted = [session](XrTime t) { return EndInserted(session, t); };
    rt.startWait = [session] { g.early.Start(g.api.wait, session); };
    rt.joinWait = [](XrFrameState& s, int64_t& returnedNs) {
        XrResult r = XR_SUCCESS;
        g.early.Join(s, r, returnedNs, -1);
        return r;
    };
    rt.sleepUntil = SleepUntil;
    return rt;
}

// The session ends: the early wait back from the runtime first. A runtime that never returns it must not hang the game's
// exit: the worker is left behind and frame generation stays off.
void Drain(const char* where) {
    Pacer::Runtime rt;
    rt.joinWait = [where](XrFrameState& s, int64_t& returnedNs) {
        XrResult r = XR_SUCCESS;
        const double from = NowMs();
        if (g.early.Join(s, r, returnedNs, kDrainLimitMs)) {
            Log("Frame generation: an early xrWaitFrame joined at %s (%d, %.1f ms)", where, (int)r, NowMs() - from);
        } else {
            g.abandoned = true;
            Log("ERROR: frame generation: the runtime did not return an xrWaitFrame within %d ms at %s; off until the game "
                "restarts", kDrainLimitMs, where);
        }
        return r;
    };
    g.pacer.Drain(rt);
}

void NoteThreads(DWORD endThread) {
    const DWORD t[3] = {g.waitThread, g.beginThread, endThread};
    if (t[0] == t[1] && t[1] == t[2]) {
        ++g.sameThreadFrames;
    } else {
        g.sameThreadFrames = 0;
        g.otherThreadSeen = true;
    }
    if (std::equal(t, t + 3, g.loggedThreads) || g.threadLogs >= kThreadLogs) return;
    ++g.threadLogs;
    std::copy(t, t + 3, g.loggedThreads);
    Log("OpenXR layer: the game's frames: xrWaitFrame on thread %lu, xrBeginFrame on %lu, xrEndFrame on %lu", t[0], t[1],
        t[2]);
}

}  // namespace

Block Decide(const Guards& c) {
    if (!c.wanted) return Block::Off;
    if (c.vectorXr) return Block::VectorXr;
    if (c.simQvfr) return Block::SimQvfr;
    if (c.stopped) return Block::Stopped;
    if (c.failed) return Block::Failed;
    if (c.warps && c.broken) return Block::Broken;
    if (c.warps && !c.quadViews) return Block::NoQuadViews;
    if (!c.started) return Block::Starting;
    if (!c.sameThread) return Block::OtherThread;
    if (!c.warps) return Block::None;
    if (!c.image) return Block::NoImage;
    if (!c.vectors) return Block::NoVectors;
    return c.fullRate ? Block::FullRate : Block::None;
}

const char* BlockText(Block b) {
    switch (b) {
        case Block::None: return "on, 2x: the game at half the refresh, a frame of ours in every slot between";
        case Block::Off: return "off ([framegen] mode=off)";
        case Block::VectorXr: return "off: VectorXR's OpenXR layer is in the process";
        case Block::SimQvfr: return "off: Sim-QVFR is in the process";
        case Block::Stopped: return "off: the mod's diagnostics stopped after a fault";
        case Block::Starting: return "waiting for the session's first frame";
        case Block::OtherThread:
            return "off: the game waits for, begins and ends its frames on different threads";
        case Block::Failed: return "off for this session: the runtime refused the inserted frames";
        case Block::Broken: return "off: the generated frames could not be drawn";
        case Block::NoQuadViews: return "off: it needs quad views ([quad] mode=quad)";
        case Block::NoImage: return "waiting for the track's image (a menu, loading); the game at its own rate";
        case Block::NoVectors:
            return "waiting for the game's motion vectors (TAA, DLAA, DLSS or FSR; none with MSAA); the game at its own rate";
        case Block::FullRate: return "automatic: the game holds the refresh, nothing is inserted";
    }
    return "off";
}

const char* PlayerText(Block b) {
    switch (b) {
        case Block::None: return "A generated frame follows every frame of the game";
        case Block::Off: return "Off";
        case Block::VectorXr: return "VectorXR is active, with frame generation of its own";
        case Block::SimQvfr: return "Sim-QVFR is active, with frame generation of its own";
        case Block::Stopped:
        case Block::Broken: return "It stopped after an error. Restart the game; the log has the details";
        case Block::Starting: return "Waiting for the first frames";
        case Block::OtherThread: return "It does not fit how the game sends its frames now";
        case Block::Failed: return "The OpenXR runtime refused the generated frames";
        case Block::NoQuadViews: return "It needs quad views";
        case Block::NoImage: return "Waiting for the track";
        case Block::NoVectors: return "The game gives no motion: turn TAA on and MSAA off in its graphics options";
        case Block::FullRate: return "The game holds the refresh rate, so nothing is generated";
    }
    return "";
}

Block Now() { return g_now.load(); }

void SetApi(const Api& api) {
    std::lock_guard lock(g.m);
    g.api = api;
}

XrResult Wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, XrTime& insertedTime) {
    insertedTime = 0;
    const int64_t from = ClockNs();
    std::unique_lock lock(g.m);
    g.session = session;
    g.waitThread = GetCurrentThreadId();
    if (g.windowMs == 0) g.windowMs = NowMs();
    const Block b = state && g.api.begin && g.api.end ? Decided() : Block::Off;
    g_now = b;
    Show(b);
    g.armed = b == Block::None;
    g_framesPerGameFrame = g.armed ? 2 : 1;
    g.pacer.coverLate = !RepeatMode();
    const bool inputs = Cfg().FramegenWarps() && (g.armed || b == Block::Starting || b == Block::OtherThread ||
                                                  b == Block::NoImage || b == Block::NoVectors || b == Block::FullRate);
    if (g_wantsInputs.exchange(inputs) && !inputs) LetGo();
    MaybeLogStats();
    if (!g.armed && !g.pacer.Pending()) {
        g.pacer.Drop();
        const PFN_xrWaitFrame wait = g.api.wait;
        lock.unlock();
        const XrResult r = wait(session, info, state);
        lock.lock();
        if (XR_SUCCEEDED(r) && state) g.pacer.NotePeriod(state->predictedDisplayPeriod);
        g.heldNs += ClockNs() - from;
        return r;
    }
    g.windowOn |= g.armed;
    Pacer::Waited w;
    const XrResult r = g.pacer.Wait(g.armed, RuntimeFor(session, info), *state, w);
    insertedTime = w.insertedTime;
    g_insertedTotal += w.insertedTime != 0;
    g.picture = Picture{};  // shown or missed: the game's textures let go
    g.heldNs += ClockNs() - from;
    if (w.kind == Pacer::Kind::Missed && g.missLogs++ < kMissLogs)
        Log("Frame generation: missed slot: the runtime's next display time %.2f refreshes past the game's last frame's, "
            "the game held %.2f ms to its wake-up",
            w.periodsAhead, Ms(w.throttledNs));
    return r;
}

void Began(XrSession session, XrResult result, double heldMs) {
    std::lock_guard lock(g.m);
    g.beginThread = GetCurrentThreadId();
    g.heldNs += (int64_t)(heldMs * 1e6);
    g.previousBeginNs = std::exchange(g.beginNs, ClockNs());
    g.pacer.Began(result, g.armed && session == g.session, RuntimeFor(session, nullptr));
}

void Ended(XrSession session, const XrFrameEndInfo* submitted, XrResult result, bool shouldRender) {
    std::lock_guard lock(g.m);
    if (!submitted) return;
    if (XR_SUCCEEDED(result)) NoteThreads(GetCurrentThreadId());
    g_realTotal += XR_SUCCEEDED(result);
    if (g_wantsInputs) {
        g.picture = Picture{};
        if (XR_SUCCEEDED(result) && shouldRender && !g.broken) Protect("inputs", [&] { TakePicture(*submitted); });
        FeedAutomatic(ClockNs());
    }
    if (XR_SUCCEEDED(result)) g.realTime = submitted->displayTime;
    const bool kept = g.armed && session == g.session && shouldRender && XR_SUCCEEDED(result) && g.kept.Copy(*submitted);
    g.pacer.RealEnded(result, submitted->displayTime, kept);
}

void SessionEnding(XrSession session) {
    std::lock_guard lock(g.m);
    if (session != g.session) return;
    Drain("xrEndSession");
    g.armed = false;
    g.sameThreadFrames = 0;
    g_framesPerGameFrame = 1;
}

void SessionGone() {
    std::lock_guard lock(g.m);
    Drain("the end of the session");
    if (!g.abandoned) g.early.Stop();
    LogStats(" (until the end of the session)");
    g.pacer.Reset();
    g.session = XR_NULL_HANDLE;
    g.armed = g.otherThreadSeen = g.firstLogged = g.misfitLogged = false;
    g.sameThreadFrames = 0;
    g.waitThread = g.beginThread = 0;
    g_framesPerGameFrame = 1;
    g_wantsInputs = false;
    LetGo();
    g.chains.clear();
    g.realTime = 0;
    g.beginNs = g.previousBeginNs = g.lastEndNs = g.heldNs = 0;
}

void SwapchainCreated(XrSwapchain chain, const XrSwapchainCreateInfo& info) {
    std::lock_guard lock(g.m);
    std::erase_if(g.chains, [&](const Chain& c) { return c.h == chain; });
    Chain c;
    c.h = chain;
    c.format = (DXGI_FORMAT)info.format;
    c.width = info.width;
    c.height = info.height;
    c.drawable = (info.usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) && info.sampleCount == 1 &&
                 info.arraySize == 1 && info.faceCount == 1 &&
                 !(info.createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT);
    g.chains.push_back(std::move(c));
}

void SwapchainGone(XrSwapchain chain) {
    std::lock_guard lock(g.m);
    if (const Chain* c = ChainOf(chain)) {
        if (!c->images.empty()) Protect("swapchain", [] { fgwarp::ForgetViews(); });
        if (g.picture.chain[0] == chain || g.picture.chain[1] == chain) g.picture = Picture{};
        std::erase_if(g.chains, [&](const Chain& x) { return x.h == chain; });
    }
    if (g.pacer.Kept() && g.kept.Uses(chain)) g.pacer.Drop();
}

void SpaceGone(XrSpace space) {
    std::lock_guard lock(g.m);
    if (g.pacer.Kept() && g.kept.Uses(space)) g.pacer.Drop();
}

int FramesPerGameFrame() { return g_framesPerGameFrame.load(); }

void Totals(uint64_t& real, uint64_t& inserted) {
    real = g_realTotal.load();
    inserted = g_insertedTotal.load();
}

bool WantsInputs() { return g_wantsInputs.load(); }

void NoteGpuMs(double ms) { g_gpuMs = ms; }

void OnFrame(bool openXrPath, bool layerLoaded, bool poseFrozen) {
    static bool logged = false;
    {
        std::lock_guard lock(g.m);
        g.poseFrozen = poseFrozen;
    }
    static bool keyDown = false;
    const Config& c = Cfg();
    const bool down = c.framegenCaptureKey && (GetAsyncKeyState(c.framegenCaptureKey) & 0x8000) &&
                      (!c.testKeyMod || (GetAsyncKeyState(c.testKeyMod) & 0x8000));
    if (down && !std::exchange(keyDown, down)) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t name[64];
        swprintf_s(name, L"framegen_%04d%02d%02d_%02d%02d%02d.fgc", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        std::lock_guard lock(g.m);
        if (g_framesPerGameFrame != 2 || !c.FramegenWarps())
            hud::ShowNotice(L"Frames not saved: frame generation is off", 2000);
        else if (fgcapture::Start(BaseDir() / L"shots" / name))
            Log("Frame generation: saving frames to %s", Narrow(name).c_str());
    }
    keyDown = down;
    const FramegenMode mode = c.framegenMode;
    const bool blocked = mode != FramegenMode::Off && (!openXrPath || !layerLoaded);
    if (blocked && !logged)
        Log("Frame generation: off: %s", !openXrPath ? "it works only with [runtime] path=openxr"
                                                     : "the mod's OpenXR layer is not loaded ([runtime] openxr_layer)");
    if (blocked && !logged && mode != FramegenMode::Repeat)
        diag::Report(diag::Level::Warning, "framegen-path", "Frame generation is on, but it works only with OpenXR: choose "
                     "it as the VR runtime ([runtime] path=openxr, openxr_layer=1). The game runs at its own rate.");
    logged = blocked;
}

}  // namespace qvfr::framegen
