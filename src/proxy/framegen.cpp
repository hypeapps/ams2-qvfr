// Frame generation 2x on the OpenXR path: see framegen.h. The timing is framegen_pace.h, the two devices
// framegen_share.h, the picture framegen_warp.h, Automatic framegen_auto.h; here are the game's side (the frame calls the
// layer hands over, the stand-in images, what a frame's picture is made from), the presenter's thread, the conditions and
// the log.
//
// The copy of the layers and what the warp is given are ported from Sim-QVFR (src/layer/framegen.cpp), PolyForm
// Noncommercial License 1.0.0.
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
#include "framegen_auto.h"
#include "framegen_capture.h"
#include "framegen_inputs.h"
#include "framegen_pace.h"
#include "framegen_share.h"
#include "framegen_timer.h"
#include "framegen_vr.h"
#include "framegen_warp.h"
#include "vectorxr_switch.h"

namespace qvfr::framegen {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kImages = 2;            // stand-in images of a swapchain: the one shown and the one being made
constexpr int kReadyFrames = 3;       // frames in a row with vectors before 2x starts
constexpr int kMissingFrames = 30;    // frames in a row without before it stops
constexpr int kTellFrames = 600;      // frames without vectors before the player is told
constexpr int kDrawFailLimit = 3;     // generated frames in a row that could not be drawn
constexpr int kImageTries = 4;        // x 500 ms for a swapchain image
constexpr float kRecentreM = 0.5f;    // a head that moved this far in a frame: the tracking space changed
constexpr float kDriftM = 0.1f;       // the eye moves on by less in a few refreshes; more is another space
constexpr double kPickShare = 0.4;    // of a refresh: how long a due frame that is not finished yet is waited for
constexpr int kImageWaitMs = 2000;    // the game for a stand-in image; then it gets it as it is
constexpr int kWaitBackMs = 2000;     // at the session's end: the runtime's xrWaitFrame (a refresh or two)
constexpr int kStopMs = 3000;         // ... the presenter as a whole
constexpr int kChainWaitMs = 5000;    // the game for a swapchain the presenter makes; then it makes it itself
constexpr int64_t kQuietMinNs = 5'000'000, kQuietMaxNs = 50'000'000;  // see QuietNs
constexpr size_t kPendingMax = 8;
constexpr int kErrorLogs = 10;
constexpr double kShortWindowS = 5;  // of the log: a menu between two others, a change of Automatic

// The runtime's xrWaitFrame, started before the xrEndFrame of the frame before: SteamVR then begins the frame a good
// part of a refresh earlier. No lock is held across it.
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
    // False: it has not returned within `limitMs`.
    bool Join(XrFrameState& state, XrResult& result, int limitMs) {
        std::unique_lock lock(m_);
        if (!cv_.wait_for(lock, std::chrono::milliseconds(limitMs), [this] { return done_; })) return false;
        done_ = false;
        state = state_;
        result = result_;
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
            lock.lock();
            state_ = s;
            result_ = r;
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
};

// A swapchain OpenComposite made. Its images stay with the presenter; OpenComposite draws into stand-ins.
struct Chain {
    XrSwapchain h = XR_NULL_HANDLE;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;
    // The game's side.
    struct Image {
        fgshare::Texture tex;
        uint64_t content = 0;  // counts what was drawn into the swapchain
    };
    std::vector<Image> images;
    int acquired = -1, released = -1, published = -1;  // published: in the last frame handed over
    uint64_t contents = 0;
    // The presenter's.
    std::vector<ID3D11Texture2D*> real;
    uint64_t shown = 0;     // the content in the last image given to the runtime, 0: a generated one
    bool filled = false;    // one was given
};
using ChainPtr = std::shared_ptr<Chain>;

// A swapchain of the runtime's, asked for by the game's thread.
struct ChainOrder {
    const XrSwapchainCreateInfo* info = nullptr;
    XrSwapchain h = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> images;
    XrResult result = XR_ERROR_RUNTIME_FAILURE;
    bool taken = false, done = false;  // by the presenter, under g.m
};

// The layers of a frame of the game. Chained structures describe the game's own frame and are not carried.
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

    // False: a layer of a type OpenComposite does not send was left out.
    bool Copy(const XrFrameEndInfo& from) {
        info = from;
        info.next = nullptr;
        layers.resize(from.layerCount);
        headers.clear();
        bool all = true;
        for (uint32_t i = 0; i < from.layerCount; ++i) {
            const XrCompositionLayerBaseHeader* src = from.layers[i];
            Layer& l = layers[i];
            if (src && src->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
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
                all = false;
            }
        }
        info.layerCount = (uint32_t)headers.size();
        info.layers = headers.data();
        return all;
    }
    template <class F>
    void EachChain(F&& f) const {
        for (const Layer& l : layers) {
            if (l.isQuad) f(l.quad.subImage.swapchain);
            for (const auto& v : l.views) f(v.subImage.swapchain);
        }
    }
    bool Uses(XrSpace space) const {
        return std::any_of(layers.begin(), layers.end(), [&](const Layer& l) {
            return (l.isQuad ? l.quad.space : l.projection.space) == space;
        });
    }
};

// A frame of the game, handed to the presenter.
struct Frame {
    struct Use {
        ChainPtr chain;
        int image = 0;
    };
    uint64_t done = 0;  // the game device's value once it is drawn
    Pace::Frame at;
    int64_t stepNs = 0;  // the game's time between the start of the frame before and this one's
    Kept kept;
    std::vector<Use> uses;
    // What the generated frames are made from, on our device.
    bool moves = false, flow = false, sharp = true, head = false;  // head: drawn from the eyes' place then
    fgwarp::EyeSource eye[2];
    int eyeUse[2] = {-1, -1};  // into `uses`
    int views = -1;            // the copies of its vectors (Session::views)
    // The presenter's.
    int64_t ready = 0;        // the slot it was finished in before it was due, 0: not before
    float moved = 0;          // how far the image last given to the runtime was moved on
    XrVector3f place[2] = {};  // the eyes' as the game drew it
};
using FramePtr = std::shared_ptr<Frame>;

struct Stats {
    uint64_t refreshes = 0, lost = 0, gaps = 0;  // lost: the runtime passed over them
    uint64_t asIs = 0, moved = 0, again = 0, empty = 0, unseenRefreshes = 0;  // the last: the headset showed nothing
    uint64_t game = 0, late = 0, unseen = 0;  // the game's frames; shown after their slot; never shown
    uint64_t endErrors = 0, discarded = 0;
    double fractions = 0, drifts = 0;  // of the moved ones; metres
    float driftMax = 0;
    Span drawCpu, drawGpu, end, interval, held, imageWait;
};

struct Session {
    XrSession h = XR_NULL_HANDLE;
    fgshare::Devices dev;
    std::thread thread;
    EarlyWait early;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    // Under g.m; `changed` on a slot, a frame taken, the end.
    std::condition_variable changed;
    bool begun = false;  // between xrBeginSession and xrEndSession
    bool running = false, quit = false;
    ChainOrder* order = nullptr;    // the game's thread waits for it
    XrResult error = XR_SUCCESS;    // the runtime ended the frame loop with it
    XrResult refused = XR_SUCCESS;  // of an xrEndFrame, for the game's next one
    bool shouldRender = false;
    Pace pace;
    std::vector<ChainPtr> chains, goneChains;  // gone: OpenComposite destroyed them, a frame may still use them
    std::vector<XrSpace> goneSpaces;
    std::deque<FramePtr> pending;
    FramePtr current;

    // The game's thread.
    Pace::Frame at;            // the frame the game is in
    int64_t ready = 0;         // the slot it would have been finished in, but for a hold for an image
    int64_t startNs = 0, beforeNs = 0;
    struct Views {
        fgshare::Texture motion[fginputs::kViews], depth[fginputs::kViews];
    } views[kImages];

    // The presenter's thread.
    struct Eyes {  // where the runtime says the eyes are in a slot
        int64_t slot = 0;
        XrSpace space = XR_NULL_HANDLE;
        XrVector3f at[2] = {};
    } eyes[8];
    GpuTimer gpu;
    bool warpHeld = false;
    int drawFailsRow = 0, endLogs = 0;
    bool stuck = false;

    ~Session() {
        if (done) CloseHandle(done);
        if (timer) CloseHandle(timer);
    }
    ChainPtr Of(XrSwapchain chain) const {
        for (const ChainPtr& c : chains)
            if (c->h == chain) return c;
        return nullptr;
    }
    template <class F>
    bool AnyFrame(F&& f) const {
        return (current && f(*current)) || std::any_of(pending.begin(), pending.end(), [&](const FramePtr& p) { return f(*p); });
    }
    bool Uses(const Chain* c, int image) const {
        return AnyFrame([&](const Frame& f) {
            return std::any_of(f.uses.begin(), f.uses.end(), [&](const Frame::Use& u) {
                return u.chain.get() == c && (image < 0 || u.image == image);
            });
        });
    }
};
using SessionPtr = std::shared_ptr<Session>;

// An eye of the game's last frame, for the next one's head motion.
struct EyeRecord {
    XrTime time = 0;
    XrSpace space = XR_NULL_HANDLE;
    fgwarp::Pose pose;
    float tan[4] = {}, focusTan[4] = {};
};
enum class Input { Ready, Skip, NoImage, NoVectors };  // Skip: this frame only (the first one, a jump)

struct State {
    std::mutex m;
    Api api;
    Presenting presenting;
    SessionPtr s;         // the one on our device
    SessionPtr released;  // ended; its device goes after the runtime's session
    bool armed = false;
    bool sharing = true;
    Block shown = Block::Off;
    // Other mods in the process, looked up once a second.
    double modulesAtMs = -1e9;
    bool vectorXr = false, vectorXrOffLogged = false, simQvfr = false, simQvfrIdleLogged = false;
    vectorxr::LiveSwitch vectorXrSwitch;
    double windowMs = 0;    // the start of the log's window
    bool windowOn = false;  // 2x was on in it
    Stats stats;
    fgwarp::Stats warp, warpBase;
    std::filesystem::path capture;  // asked for with the key
    // The picture: the game's thread.
    EyeRecord record[2];
    XrTime realTime = 0;  // the game's last frame
    int readyRow = 0, missingRow = 0;
    Input missing = Input::NoImage;
    bool ready = false, poseFrozen = false, misfitLogged = false, layerLogged = false;
    // Automatic.
    Automatic automatic;
    int belowPercent = 0, headroomPercent = 0;
    int64_t lastEndNs = 0, heldNs = 0;  // the game's last xrEndFrame, and what it was held since
};
State& g = *new State;  // never destroyed: a thread may outlive the DLL's statics
std::atomic<int> g_framesPerGameFrame{1};
std::atomic<Block> g_now{Block::Off};
std::atomic<uint64_t> g_gameTotal{0}, g_shownTotal{0};
std::atomic<bool> g_wantsInputs{false};
std::atomic<bool> g_broken{false};     // the generated frames cannot be drawn
std::atomic<bool> g_abandoned{false};  // a presenter never came back from the runtime
std::atomic<double> g_gpuMs{0};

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

// ---------------------------------------------------------------- the log

void LogStats(const char* why, bool always = false) {
    const double now = NowMs();
    const double sec = (now - g.windowMs) / 1000.0;
    if (sec < kShortWindowS && !always) return;  // goes on in the next one
    g.windowMs = now;
    const bool on = std::exchange(g.windowOn, false);
    const Stats s = std::exchange(g.stats, Stats{});
    const fgwarp::Stats w = g.warp, b = std::exchange(g.warpBase, g.warp);
    const Automatic::Time t = g.automatic.TakeTime();
    if (!s.refreshes) return;
    using U = unsigned long long;
    Log("Frame generation, %s, %.1f s%s: %llu refreshes: %llu showed a frame of the game in its place (%.1f/s), %llu one "
        "moved on (%.1f/s), %llu nothing new, %llu were lost (%.2f%%), %llu empty, %llu with the headset off; gaps over %lld refreshes %llu",
        on ? "2x" : "own rate", sec, why, (U)s.refreshes, (U)s.asIs, s.asIs / sec, (U)s.moved, s.moved / sec, (U)s.again,
        (U)s.lost, 100.0 * (double)s.lost / (double)s.refreshes, (U)s.empty, (U)s.unseenRefreshes,
        (long long)Pace::kStallSlots, (U)s.gaps);
    Log("Frame generation, the game: %llu frames (%.1f/s), %llu after their place, %llu never seen; shown %d refreshes after "
        "their start; interval %.2f / %.2f ms, held to its pace %.2f / %.2f, for an image %.2f / %.2f (average / longest)",
        (U)s.game, s.game / sec, (U)s.late, (U)s.unseen, g.s ? g.s->pace.Lead() : 0, s.interval.Average(),
        Ms(s.interval.max), s.held.Average(), Ms(s.held.max), s.imageWait.Average(), Ms(s.imageWait.max));
    Log("Frame generation, the presenter: a generated frame takes %.2f / %.2f ms on the GPU, %.2f / %.2f on the CPU, "
        "xrEndFrame %.2f / %.2f ms; refused by the runtime %llu, discarded %llu",
        s.drawGpu.Average(), Ms(s.drawGpu.max), s.drawCpu.Average(), Ms(s.drawCpu.max), s.end.Average(), Ms(s.end.max),
        (U)s.endErrors, (U)s.discarded);
    if (s.moved)
        Log("Frame generation picture: moved along the vectors by %.3f of their span on average, the eyes by %.2f / %.2f mm "
            "(average / longest); eyes with focus's own "
            "vectors %llu (%llu read at the eye's density), with optical flow %llu, checked against the frame before %llu, failed %llu of %llu; textures "
            "%.1f MB",
            s.fractions / (double)s.moved, 1000 * s.drifts / (double)s.moved, 1000 * s.driftMax, (U)(w.withFocus - b.withFocus), (U)(w.focusReduced - b.focusReduced), (U)(w.withFlow - b.withFlow),
            (U)(w.checked - b.checked), (U)(w.failed - b.failed), (U)(w.drawn + w.failed - b.drawn - b.failed),
            (double)w.bytes / 1048576.0);
    if (Cfg().framegenMode == FramegenMode::Auto && t.twoXSeconds + t.fullSeconds > 0)
        Log("Frame generation, automatic: %.1f s at 2x, %.1f s at the full rate, %d changes", t.twoXSeconds, t.fullSeconds,
            t.switches);
}

void MaybeLogStats() {
    const int interval = Cfg().statsIntervalS;
    if (interval > 0 && NowMs() - g.windowMs >= interval * 1000.0) LogStats("");
}

void Show(Block b) {
    if (b == g.shown) return;
    LogStats(" (until the change)");
    g.shown = b;
    Log("Frame generation: %s", BlockText(b));
    // The lasting states for the settings app's Status page, not every menu and change of Automatic.
    if (Cfg().framegenMode != FramegenMode::Off && b != Block::Starting && b != Block::NoImage && b != Block::FullRate)
        diag::Set("Frame generation", BlockText(b));
}

// ---------------------------------------------------------------- the conditions

void FindModules() {
    if (NowMs() - g.modulesAtMs < 1000) return;
    g.modulesAtMs = NowMs();
    const bool vectorXrLayer = GetModuleHandleW(L"XR_APILAYER_DIENERTECH_VECTORXR.dll") != nullptr;
    g.vectorXr = vectorXrLayer && g.vectorXrSwitch.On(vectorxr::SettingsFile());
    if (vectorXrLayer && !g.vectorXr && !g.vectorXrOffLogged) {
        g.vectorXrOffLogged = true;
        Log("Frame generation: VectorXR's OpenXR layer is loaded but VectorXR is off in its app; it does not matter here");
    }
    const bool loaded = GetModuleHandleW(L"sim-qvfr.dll") != nullptr;
    g.simQvfr = loaded && SimQvfrStarted();
    if (loaded && !g.simQvfr && !g.simQvfrIdleLogged) {
        g.simQvfrIdleLogged = true;
        Log("Frame generation: Sim-QVFR's OpenXR layer is loaded but idle in this game; it does not matter here");
    }
}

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

// `own`: for the session as it is, else for one that could start now.
Guards Conditions(bool own) {
    Guards c;
    c.wanted = Cfg().framegenMode != FramegenMode::Off;
    if (!c.wanted) return c;
    FindModules();
    c.vectorXr = g.vectorXr;
    c.simQvfr = g.simQvfr;
    c.stopped = g_diagDisabled.load();
    c.failed = g_abandoned;
    c.warps = Cfg().FramegenWarps();
    c.broken = g_broken;
    c.quadViews = Cfg().quadMode == QuadMode::Quad;
    c.own = own;
    c.sharing = g.sharing;
    c.started = g.realTime != 0;
    c.image = g.ready || g.missing != Input::NoImage;
    c.vectors = g.ready;
    ConfigureAutomatic();
    c.fullRate = Cfg().framegenMode == FramegenMode::Auto && g.automatic.Now() == Automatic::Mode::Full;
    return c;
}

// Before a frame of the game.
void Settle(bool own) {
    if (g.windowMs == 0) g.windowMs = NowMs();
    const Block b = Decide(Conditions(own));
    g_now = b;
    Show(b);
    g.armed = own && b == Block::None;
    g.windowOn |= g.armed;
    g_framesPerGameFrame = g.armed ? 2 : 1;
    const bool inputs = own && Cfg().FramegenWarps() && (g.armed || b == Block::Starting || b == Block::NoImage ||
                                                         b == Block::NoVectors || b == Block::FullRate);
    if (g_wantsInputs.exchange(inputs) && !inputs) {
        g.ready = false;
        g.readyRow = g.missingRow = 0;
        g.missing = Input::NoImage;
        for (EyeRecord& r : g.record) r = EyeRecord{};
        if (g.s)
            for (Session::Views& v : g.s->views) v = Session::Views{};  // the frames hold what they still need
    }
    MaybeLogStats();
}

// A frame of the game for Automatic: what it needs, without the time it was held.
void FeedAutomatic(int64_t now, int64_t period) {
    const int64_t last = std::exchange(g.lastEndNs, now), held = std::exchange(g.heldNs, 0);
    if (last && now - last <= Pace::kStallSlots * period) g.stats.interval.Add(now - last);
    if (Cfg().framegenMode != FramegenMode::Auto || !g.ready || !last) return;
    const int64_t interval = now - last;
    const Automatic::Switch s =
        g.automatic.Frame(now, period, interval, std::max<int64_t>(0, interval - held), (int64_t)(g_gpuMs * 1e6));
    if (!s.happened) return;
    if (s.to == Automatic::Mode::Full)
        Log("Frame generation, automatic: to the full rate: the game needs %.2f ms on the CPU and %.2f ms on the GPU (90%% "
            "of its frames), under %.2f ms", s.cpuMs, s.gpuMs, Ms(g.automatic.ReturnNeedNs()));
    else
        Log("Frame generation, automatic: to 2x: the game held %.0f%% of the refresh, under %d%%", 100 * s.delivered,
            g.belowPercent);
}

// ---------------------------------------------------------------- the picture, on the game's thread

// A view's vectors and depth, copied to our device: the game's next frame draws over them.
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
    to.headInVectors = !from.headRemoved && !g.poseFrozen;
    return true;
}

// One eye of the game's frame: the composed image, the views' vectors, this frame's pose and the one before's.
Input TakeEye(Session& s, int e, const XrCompositionLayerProjection& layer, const compose::Layout& l, XrTime time,
              Frame& out) {
    const XrCompositionLayerProjectionView& v = layer.views[e];
    const XrRect2Di& r = v.subImage.imageRect;
    int use = -1;
    for (size_t i = 0; i < out.uses.size(); ++i)
        if (out.uses[i].chain->h == v.subImage.swapchain) use = (int)i;
    const Chain* chain = use < 0 ? nullptr : out.uses[use].chain.get();
    if (!chain || v.subImage.imageArrayIndex || r.offset.x || r.offset.y || r.extent.width != (int32_t)l.gridW ||
        r.extent.height != (int32_t)l.gridH || chain->width != l.gridW || chain->height != l.gridH) {
        if (!std::exchange(g.misfitLogged, true))
            Log("Frame generation: the composed eye (%u x %u) does not fit its swapchain (%s, %u x %u, shown %d x %d from "
                "(%d, %d), slice %u): no generated frames", l.gridW, l.gridH, chain ? "known" : "unknown",
                chain ? chain->width : 0, chain ? chain->height : 0, r.extent.width, r.extent.height, r.offset.x,
                r.offset.y, v.subImage.imageArrayIndex);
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
    if (out.views < 0) return Input::Skip;

    fgwarp::EyeSource& to = out.eye[e];
    out.eyeUse[e] = use;
    to.colour = chain->images[out.uses[use].image].tex.ours;
    to.w = l.gridW;
    to.h = l.gridH;
    std::copy(tan, tan + 4, to.tan);
    to.pose = now.pose;
    to.before = before.pose;
    to.time = time;
    to.beforeTime = before.time;
    if (!CopyView(s, out.views, e, outer, now.tan, before.tan, to.outer)) return Input::Skip;
    to.hasFocus = fginputs::Get(2 + e, focus) && focus.fresh &&
                  CopyView(s, out.views, 2 + e, focus, now.focusTan, before.focusTan, to.focus);
    const float edge = l.legacyEdge ? l.featherPx : l.smoothen * ((float)l.focusW - 2 * l.marginPx);
    to.feather = l.focusW ? (l.marginPx + edge) / (float)l.focusW : 0;
    return Input::Ready;
}

// What the frame's generated ones are made from, if it has what it takes.
void TakePicture(Session& s, Frame& out) {
    Input input = Input::NoImage;
    compose::Composed image[2];
    const bool composed = compose::TakeLast(0, image[0]) & compose::TakeLast(1, image[1]);
    for (const Kept::Layer& l : out.kept.layers) {
        if (!composed || l.isQuad || l.projection.type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        if (l.projection.viewCount != 2) break;
        const Input eye[2] = {TakeEye(s, 0, l.projection, image[0].layout, out.at.time, out),
                              TakeEye(s, 1, l.projection, image[1].layout, out.at.time, out)};
        input = std::max(eye[0], eye[1]);
        break;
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

// ---------------------------------------------------------------- the presenter's thread

// The next image of the runtime's swapchain, drawn by `draw`. One that was acquired always gets a picture, since the
// runtime shows the last released one.
template <class F>
bool Give(const Api& api, Chain& c, F&& draw) {
    const XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t index = 0;
    if (XR_FAILED(api.acquire(c.h, &ai, &index))) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 500'000'000;
    XrResult w = XR_TIMEOUT_EXPIRED;
    for (int i = 0; i < kImageTries && w == XR_TIMEOUT_EXPIRED; ++i) w = api.waitImage(c.h, &wi);
    const bool ok = w == XR_SUCCESS && index < c.real.size();
    if (ok) draw(c.real[index]);
    const XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(api.release(c.h, &ri)) || !ok) return false;
    c.filled = true;
    return true;
}

void CopyAsIs(Session& s, const Api& api, const Frame::Use& u) {
    Chain& c = *u.chain;
    const Chain::Image& from = c.images[u.image];
    if (c.shown == from.content) return;
    if (Give(api, c, [&](ID3D11Texture2D* to) {
            s.dev.OursContext()->CopySubresourceRegion(to, 0, 0, 0, 0, from.tex.ours.Get(), 0, nullptr);
        }))
        c.shown = from.content;
}

// The view of the frame's layers that eye `e` was moved on in.
XrPosef* PoseOf(Frame& f, int e) {
    for (Kept::Layer& l : f.kept.layers)
        if (!l.isQuad && l.views.size() == 2) return &l.views[e].pose;
    return nullptr;
}
// The eyes stand `drift` (metres, the layers' space) past where the game drew them.
void PlaceEyes(Frame& f, const XrVector3f (&drift)[2]) {
    if (!f.moves) return;
    for (int e = 0; e < 2; ++e)
        if (XrPosef* p = PoseOf(f, e)) p->position = {f.place[e].x + drift[e].x, f.place[e].y + drift[e].y, f.place[e].z + drift[e].z};
}

// The frame as the game drew it.
void ShowAsIs(Session& s, const Api& api, Frame& f) {
    Protect("a frame of the game", [&] {
        for (const Frame::Use& u : f.uses) CopyAsIs(s, api, u);
        f.moved = 0;
        PlaceEyes(f, {});
    });
}

// Where the eyes are in this slot, kept for the slots after it.
void LocateEyes(Session& s, const Api& api, const Frame& f, int64_t slot, XrTime time) {
    Session::Eyes& to = s.eyes[slot % std::size(s.eyes)];
    to = {};
    if (!api.locateViews) return;
    for (const Kept::Layer& l : f.kept.layers) {
        if (l.isQuad || l.views.size() != 2) continue;
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = time;
        li.space = l.projection.space;
        XrViewState state{XR_TYPE_VIEW_STATE};
        XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t n = 0;
        if (XR_SUCCEEDED(api.locateViews(s.h, &li, &state, 2, &n, v)) && n == 2 &&
            (state.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT))
            to = {slot, li.space, {v[0].pose.position, v[1].pose.position}};
        return;
    }
}
// How far the eyes moved from the frame's own slot to this one. What the game predicted for its slot may be off; that
// stays as it is, so it does not come and go with every other frame.
void Drift(const Session& s, const Frame& f, int64_t slot, XrVector3f (&drift)[2]) {
    const Session::Eyes &now = s.eyes[slot % std::size(s.eyes)], &then = s.eyes[f.at.due % std::size(s.eyes)];
    if (!f.head || !now.slot || now.slot != slot || then.slot != f.at.due || now.space != then.space) return;
    for (int e = 0; e < 2; ++e) {
        const XrVector3f d{now.at[e].x - then.at[e].x, now.at[e].y - then.at[e].y, now.at[e].z - then.at[e].z};
        if (d.x * d.x + d.y * d.y + d.z * d.z < kDriftM * kDriftM) drift[e] = d;
    }
}

void CaptureStep(ID3D11DeviceContext* c) {
    std::filesystem::path file;
    {
        std::lock_guard lock(g.m);
        file = std::exchange(g.capture, {});
    }
    if (!file.empty() && fgcapture::Start(file)) Log("Frame generation: saving frames to %s", Narrow(file.filename()).c_str());
    bool saved = false;
    if (!fgcapture::Active() || !fgcapture::Step(c, saved)) return;
    Log(saved ? "Frame generation: frames saved for the replay" : "ERROR: frame generation: the frames could not be saved");
    hud::ShowNotice(saved ? L"Frames saved" : L"Frames not saved", 2000);
}

// The tone and the optical flow of a frame that will be moved on: the flow unit works on them beside the GPU.
void PrepareMoves(Session& s, const Frame& f) {
    Protect("picture", [&] {
        ID3D11DeviceContext* c = s.dev.OursContext();
        fgwarp::SetLog([](const char* line) { Log("%s", line); });
        s.warpHeld = true;
        if (!fgwarp::Ready(c)) return;
        fgwarp::UseFlow(f.flow);
        fgwarp::UseSharp(f.sharp);
        for (int e = 0; e < 2; ++e) fgwarp::Prepare(c, e, f.eye[e], f.uses[f.eyeUse[e]].chain->format);
    });
}

// The frame moved on by `fraction` of its vectors' span, the eyes by `drift`. False: shown as the game drew it.
bool ShowMoved(Session& s, const Api& api, Frame& f, float fraction, const XrVector3f (&drift)[2]) {
    bool ok = false;
    Protect("picture", [&] {
        ID3D11DeviceContext* c = s.dev.OursContext();
        for (int i = 0; i < (int)f.uses.size(); ++i)
            if (i != f.eyeUse[0] && i != f.eyeUse[1]) CopyAsIs(s, api, f.uses[i]);
        int drawn = 0;
        for (int e = 0; e < 2; ++e) {
            Chain& chain = *f.uses[f.eyeUse[e]].chain;
            float m[9];
            fgwarp::PoseMatrix(f.eye[e].pose, m);
            for (int k = 0; k < 3; ++k) f.eye[e].drift[k] = m[k] * drift[e].x + m[3 + k] * drift[e].y + m[6 + k] * drift[e].z;
            Give(api, chain, [&](ID3D11Texture2D* to) {
                chain.shown = 0;
                if (!fgwarp::Draw(c, e, f.eye[e], to, chain.format, fraction)) {
                    c->CopySubresourceRegion(to, 0, 0, 0, 0, f.eye[e].colour.Get(), 0, nullptr);
                    return;
                }
                ++drawn;
                if (e == 0 && fgcapture::Active()) fgcapture::Take(c, f.eye[e], to, chain.format, fraction);
            });
        }
        ok = drawn == 2;
        CaptureStep(c);
    });
    if (ok) {
        s.drawFailsRow = 0;
        f.moved = fraction;
        PlaceEyes(f, drift);
        return true;
    }
    if (++s.drawFailsRow >= kDrawFailLimit && !g_broken) {
        g_broken = true;
        Log("ERROR: frame generation: %d generated frames in a row could not be drawn; off until the game restarts",
            s.drawFailsRow);
    }
    return false;
}

// Set on the timer, or at once without one.
void Until(Session& s, int64_t ns, HANDLE event) {
    const int64_t left = ns - ClockNs();
    if (left <= 0 || !s.timer) return;
    LARGE_INTEGER due;
    due.QuadPart = -left / 100;  // relative, in 100 ns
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
        s.changed.notify_all();  // the frame before gave its images back
        return true;
    }
}

// Virtual Desktop's runtime hands the frames over on a thread of its own: from an xrEndFrame on it sends that frame, waits
// for the next refresh and begins the compositor's next frame. A swapchain made meanwhile blocks both until they fail
// after 10 s. An xrWaitFrame called after the xrEndFrame returns at most 2 ms before the thread is done; one called before
// it, as EarlyWait does, and the session's first say nothing about it. Hence a refresh to be sure.
int64_t QuietNs(int64_t period) { return std::clamp(period, kQuietMinNs, kQuietMaxNs); }

bool Ordered(const Session& s) {
    std::lock_guard lock(g.m);
    return s.order != nullptr;
}

void MakeOrder(XrSession session, const Api& api, ChainOrder& o) {
    o.result = api.createSwapchain(session, o.info, &o.h);
    if (XR_FAILED(o.result)) return;
    uint32_t n = 0;
    std::vector<XrSwapchainImageD3D11KHR> im;
    o.result = api.images(o.h, 0, &n, nullptr);
    if (XR_SUCCEEDED(o.result)) {
        im.resize(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        o.result = api.images(o.h, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(im.data()));
    }
    for (const auto& i : im) o.images.push_back(i.texture);
    if (XR_SUCCEEDED(o.result)) return;
    Log("ERROR: frame generation: xrEnumerateSwapchainImages = %d", (int)o.result);
    api.destroySwapchain(o.h);
    o.h = XR_NULL_HANDLE;
}

// The swapchain the game waits for, in a frame that is begun, its xrWaitFrame called after the last xrEndFrame, and with no
// call of ours in the runtime. The frame is a refresh late for it.
void TakeOrder(Session& s, const Api& api, int64_t period) {
    std::this_thread::sleep_for(std::chrono::nanoseconds(QuietNs(period)));
    ChainOrder* o = nullptr;
    {
        std::lock_guard lock(g.m);
        o = s.order;
        if (!o) return;
        o->taken = true;
    }
    MakeOrder(s.h, api, *o);
    std::lock_guard lock(g.m);
    s.order = nullptr;
    o->done = true;
    s.changed.notify_all();
}

// What OpenComposite destroyed, once no frame uses it.
void Bury(Session& s, const Api& api, bool all) {
    std::vector<ChainPtr> chains;
    std::vector<XrSpace> spaces;
    {
        std::lock_guard lock(g.m);
        std::erase_if(s.goneChains, [&](const ChainPtr& c) {
            if (!all && s.Uses(c.get(), -1)) return false;
            chains.push_back(c);
            return true;
        });
        std::erase_if(s.goneSpaces, [&](XrSpace h) {
            if (!all && s.AnyFrame([&](const Frame& f) { return f.kept.Uses(h); })) return false;
            spaces.push_back(h);
            return true;
        });
    }
    if (!chains.empty()) Protect("swapchain", [] { fgwarp::ForgetViews(); });
    for (const ChainPtr& c : chains) api.destroySwapchain(c->h);
    for (const XrSpace h : spaces) api.destroySpace(h);
}

// One refresh: the frame begun for `state`, up to its xrEndFrame.
void Refresh(Session& s, const Api& api, const Presenting& out, const XrFrameState& state, int64_t begunNs) {
    int64_t slot, period;
    bool render;
    {
        std::lock_guard lock(g.m);
        const Pace::Slot& now = s.pace.Tick(state.predictedDisplayTime, state.predictedDisplayPeriod);
        slot = now.index;
        period = s.pace.Period();
        render = s.shouldRender = state.shouldRender == XR_TRUE;
        if (now.spanned > Pace::kStallSlots) {
            ++g.stats.gaps;
        } else {
            g.stats.refreshes += (uint64_t)now.spanned;
            g.stats.lost += (uint64_t)(now.spanned - 1);
        }
        s.changed.notify_all();  // the game may start its next frame
    }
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
    bool fresh = false, moved = false;
    float fraction = 0, driftM = 0;
    if (f && render) {
        LocateEyes(s, api, *f, slot, state.predictedDisplayTime);
        const bool moves = f->moves && g_wantsInputs && !g_broken;
        const int64_t past = slot - f->at.due;
        if (taken && moves) PrepareMoves(s, *f);
        if (moves && past > 0) {
            fraction = MoveOn(past, f->at.due - f->at.before, period, f->stepNs);
            if (fraction > f->moved) {
                s.gpu.Begin(s.dev.Ours(), c);
                XrVector3f drift[2] = {};
                Drift(s, *f, slot, drift);
                driftM = std::hypot(drift[0].x, drift[0].y, drift[0].z);
                fresh = moved = ShowMoved(s, api, *f, fraction, drift);
                s.gpu.End(c);
                if (!moved) ShowAsIs(s, api, *f);
            }
        } else {
            ShowAsIs(s, api, *f);
        }
        fresh |= taken;
    }
    const uint64_t value = s.dev.OursSignal();
    const int64_t drawnNs = ClockNs();

    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    if (f && std::all_of(f->uses.begin(), f->uses.end(), [](const Frame::Use& u) { return u.chain->filled; }))
        info = f->kept.info;
    info.displayTime = state.predictedDisplayTime;
    const XrFrameEndInfo* send = out.prepare ? out.prepare(&info, render) : &info;
    const int64_t endNs = ClockNs();
    const XrResult r = api.end(s.h, send);
    const int64_t endedNs = ClockNs();
    if (out.ended) out.ended(r);
    if (XR_FAILED(r) && s.endLogs++ < kErrorLogs) Log("Frame generation: the runtime refused a frame: %d", (int)r);
    if (XR_SUCCEEDED(r) && out.shown) out.shown(state.predictedDisplayTime, period, fresh || !render);

    double gpuMs = -1;
    const bool timed = s.gpu.Take(c, gpuMs) && gpuMs >= 0;
    Bury(s, api, false);
    std::lock_guard lock(g.m);
    if (f) {
        for (const Frame::Use& u : f->uses) u.chain->images[u.image].tex.read = value;
        if (f->views >= 0)
            for (int v = 0; v < fginputs::kViews; ++v)
                s.views[f->views].motion[v].read = s.views[f->views].depth[v].read = value;
    }
    Stats& st = g.stats;
    if (XR_FAILED(r)) {
        ++st.endErrors;
        s.refused = r;
    } else if (!render) {
        ++st.unseenRefreshes;
    } else if (!info.layerCount) {
        ++st.empty;
    } else if (moved) {
        ++st.moved;
        st.fractions += fraction;
        st.drifts += driftM;
        st.driftMax = std::max(st.driftMax, driftM);
    } else {
        ++(fresh ? st.asIs : st.again);
    }
    g_shownTotal += fresh && XR_SUCCEEDED(r);
    st.end.Add(endedNs - endNs);
    if (moved) st.drawCpu.Add(drawnNs - from);
    if (timed) st.drawGpu.Add((int64_t)(gpuMs * 1e6));
    g.warp = fgwarp::GetStats();
}

void Present(SessionPtr held) {
    Session& s = *held;
    SetThreadDescription(GetCurrentThread(), L"QVFR frame generation");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const clones::RawScope ours;  // the mod's hooks leave this thread's drawing alone
    Api api;
    Presenting out;
    {
        std::lock_guard lock(g.m);
        api = g.api;
        out = g.presenting;
    }
    XrResult r = XR_SUCCESS;
    s.early.Start(api.wait, s.h);
    bool quiet = false;  // this frame's xrWaitFrame was called after the last xrEndFrame
    for (;;) {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        auto quit = [&] {
            std::lock_guard lock(g.m);
            return s.quit;
        };
        for (int waitedMs = 0; !s.early.Join(state, r, 100);)
            if (quit() && (waitedMs += 100) >= kWaitBackMs) {
                s.stuck = true;
                return;
            }
        if (XR_FAILED(r) || quit()) break;
        const XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
        r = api.begin(s.h, &bi);
        if (XR_FAILED(r)) break;
        if (quiet && Ordered(s)) TakeOrder(s, api, state.predictedDisplayPeriod);
        const int64_t begunNs = ClockNs();
        if (r == XR_FRAME_DISCARDED) {
            std::lock_guard lock(g.m);
            ++g.stats.discarded;
        }
        quiet = Ordered(s);
        if (!quiet) s.early.Start(api.wait, s.h);
        Refresh(s, api, out, state, begunNs);
        if (quiet) s.early.Start(api.wait, s.h);
    }
    std::lock_guard lock(g.m);
    if (XR_FAILED(r)) {
        s.error = r;
        Log("Frame generation: the runtime ended the frame loop: %d", (int)r);
    }
    s.running = false;
    s.changed.notify_all();
}

// No call of the presenter's is in the runtime afterwards. A runtime that never gives one back must not hang the game's
// exit: the presenter is left behind and frame generation stays off.
void Stop(const SessionPtr& s, const char* where) {
    if (!s) return;
    {
        std::lock_guard lock(g.m);
        s->quit = true;
        s->begun = s->running = false;
        s->changed.notify_all();
    }
    if (!s->thread.joinable()) return;
    const bool ended = WaitForSingleObject((HANDLE)s->thread.native_handle(), kStopMs) == WAIT_OBJECT_0;
    if (ended) s->thread.join();
    else s->thread.detach();
    if (ended && !s->stuck) {
        s->early.Stop();
        return;
    }
    g_abandoned = true;
    new SessionPtr(s);  // left to the threads that are still in the runtime
    Log("ERROR: frame generation: the runtime did not give a frame call back at %s; off until the game restarts", where);
}

}  // namespace

bool SimQvfrStarted() {
    return GetEnvironmentVariableW(L"SIM_QVFR_INI", nullptr, 0) > 1;  // the size with the terminator: 1 is an empty value
}

Block Decide(const Guards& c) {
    if (!c.wanted) return Block::Off;
    if (c.vectorXr) return Block::VectorXr;
    if (c.simQvfr) return Block::SimQvfr;
    if (c.stopped) return Block::Stopped;
    if (c.failed) return Block::Failed;
    if (c.warps && c.broken) return Block::Broken;
    if (c.warps && !c.quadViews) return Block::NoQuadViews;
    if (!c.sharing) return Block::NoSharing;
    if (!c.own) return Block::Restart;
    if (!c.started) return Block::Starting;
    if (!c.warps) return Block::None;
    if (!c.image) return Block::NoImage;
    if (!c.vectors) return Block::NoVectors;
    return c.fullRate ? Block::FullRate : Block::None;
}

const char* BlockText(Block b) {
    switch (b) {
        case Block::None: return "on, 2x: the game at half the refresh, a frame of ours in every slot between";
        case Block::Off: return "off ([framegen] mode=off)";
        case Block::VectorXr: return "off: VectorXR is on (its own frame generation)";
        case Block::SimQvfr: return "off: Sim-QVFR runs in this game";
        case Block::Stopped: return "off: the mod's diagnostics stopped after a fault";
        case Block::Restart: return "off until the game restarts: the headset's session started without it";
        case Block::NoSharing: return "off: the graphics driver cannot share textures between two devices";
        case Block::Starting: return "waiting for the session's first frame";
        case Block::Failed: return "off until the game restarts: the runtime did not give a frame call back";
        case Block::Broken: return "off: the generated frames could not be drawn";
        case Block::NoQuadViews: return "off: it needs quad views ([quad] mode=quad)";
        case Block::NoImage: return "waiting for the track's image (a menu, loading); the game at its own rate";
        case Block::NoVectors:
            return "waiting for the game's motion vectors (TAA, DLAA, DLSS or FSR; none with MSAA); the game at its own rate";
        case Block::FullRate: return "automatic: the game holds the refresh, nothing is generated";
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
        case Block::Failed:
        case Block::Broken: return "It stopped after an error. Restart the game; the log has the details";
        case Block::Restart: return "It starts with the game: restart the game to use it";
        case Block::NoSharing: return "The graphics driver does not support it";
        case Block::Starting: return "Waiting for the first frames";
        case Block::NoQuadViews: return "It needs quad views";
        case Block::NoImage: return "Waiting for the track";
        case Block::NoVectors: return "The game gives no motion: turn TAA on and MSAA off in its graphics options";
        case Block::FullRate: return "The game holds the refresh rate, so nothing is generated";
    }
    return "";
}

Block Now() { return ovr::Active() ? (Block)ovr::NowBlock() : g_now.load(); }

void SetApi(const Api& api) {
    std::lock_guard lock(g.m);
    g.api = api;
}

void SetPresenting(const Presenting& p) {
    std::lock_guard lock(g.m);
    g.presenting = p;
}

// ---------------------------------------------------------------- the session

XrResult CreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session, ID3D11Device** device) {
    SessionGone();
    const PFN_xrCreateSession create = g.api.createSession;
    const XrGraphicsBindingD3D11KHR* binding = nullptr;
    if (info && info->next && static_cast<const XrBaseInStructure*>(info->next)->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR)
        binding = static_cast<const XrGraphicsBindingD3D11KHR*>(info->next);
    if (device) *device = binding ? binding->device : nullptr;
    SessionPtr s;
    if (binding && binding->device && g.api.begin && g.api.end && g.api.images && g.api.acquire && g.api.waitImage &&
        g.api.release && g.api.createSwapchain && g.api.destroySwapchain && g.api.destroySpace) {
        std::lock_guard lock(g.m);
        const Block b = Decide(Conditions(true));
        if (b == Block::None || b == Block::Starting || b == Block::NoImage || b == Block::NoVectors || b == Block::FullRate ||
            b == Block::NoSharing) {
            s = std::make_shared<Session>();
            const char* why = "";
            g.sharing = s->dev.Open(binding->device, why);
            if (!g.sharing) {
                Log("Frame generation: no device of its own: %s", why);
                s = nullptr;
            }
        }
    }
    if (s) {
        XrGraphicsBindingD3D11KHR ours = *binding;
        ours.device = s->dev.Ours();
        XrSessionCreateInfo ci = *info;
        ci.next = &ours;
        const XrResult r = create(instance, &ci, session);
        if (XR_SUCCEEDED(r)) {
            s->h = *session;
            if (device) *device = ours.device;
            std::lock_guard lock(g.m);
            g.s = s;
            Log("Frame generation: the session runs on a device of its own");
            return r;
        }
        Log("Frame generation: the runtime refused a session on a device of its own (%d)", (int)r);
        std::lock_guard lock(g.m);
        g.sharing = false;
    }
    return create(instance, info, session);
}

namespace {

// The session on our device, when it is this one.
SessionPtr Own(XrSession session) {
    std::lock_guard lock(g.m);
    return g.s && g.s->h == session ? g.s : nullptr;
}
SessionPtr Own() {
    std::lock_guard lock(g.m);
    return g.s;
}

}  // namespace

bool Owns(XrSession session) { return Own(session) != nullptr; }

void SessionBegun(XrSession session) {
    const SessionPtr s = Own(session);
    if (!s || s->thread.joinable()) return;
    std::lock_guard lock(g.m);
    s->begun = true;
}

void Quiet(XrSession session) {
    const SessionPtr s = Own(session);
    if (!s || s->thread.get_id() != std::this_thread::get_id()) return;
    int64_t period = 0;
    {
        std::lock_guard lock(g.m);
        period = s->pace.Period();
    }
    std::this_thread::sleep_for(std::chrono::nanoseconds(2 * QuietNs(period)));  // its xrWaitFrame was an early one
}

void SessionEnding(XrSession session) {
    Stop(Own(session), "xrEndSession");
    g_framesPerGameFrame = 1;
}

void SessionGone() {
    const SessionPtr s = Own();
    if (!s) return;
    Stop(s, "the end of the session");
    const bool alone = !g_abandoned;
    if (alone) {
        Bury(*s, g.api, true);
        Protect("release", [] {
            fgcapture::Cancel();
            fgwarp::Release();
        });
    }
    std::lock_guard lock(g.m);
    LogStats(" (until the end of the session)", true);
    g.s = nullptr;
    if (alone) {
        s->pending.clear();
        s->current = nullptr;
        s->chains.clear();
        for (Session::Views& v : s->views) v = Session::Views{};
        g.released = s;
    }
    g.warp = g.warpBase = fgwarp::Stats{};
    g.armed = g.misfitLogged = g.layerLogged = g.ready = false;
    g.readyRow = g.missingRow = 0;
    g.missing = Input::NoImage;
    for (EyeRecord& r : g.record) r = EyeRecord{};
    g.realTime = 0;
    g.lastEndNs = g.heldNs = 0;
    g_framesPerGameFrame = 1;
    g_wantsInputs = false;
}

void SessionReleased() {
    std::lock_guard lock(g.m);
    g.released = nullptr;
}

// ---------------------------------------------------------------- the game's frame calls

XrResult Wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    const SessionPtr s = Own(session);
    std::unique_lock lock(g.m);
    Settle(s != nullptr);
    if (!s) {
        const PFN_xrWaitFrame wait = g.api.wait;
        lock.unlock();
        return wait(session, info, state);
    }
    if (!state) return XR_ERROR_VALIDATION_FAILURE;
    if (s->begun && !s->thread.joinable()) {
        s->quit = false;
        s->running = true;
        s->error = XR_SUCCESS;
        s->thread = std::thread(Present, s);
    }
    const int every = g.armed ? 2 : 1;
    const int64_t from = ClockNs();
    s->changed.wait(lock, [&] { return XR_FAILED(s->error) || !s->running || s->pace.Ready(every); });
    if (XR_FAILED(s->error)) return s->error;
    if (!s->running) return XR_ERROR_SESSION_NOT_RUNNING;
    s->at = s->pace.Start(every);
    s->ready = 0;
    s->beforeNs = std::exchange(s->startNs, ClockNs());
    g.heldNs += s->startNs - from;
    g.stats.held.Add(s->startNs - from);
    state->predictedDisplayTime = s->at.time;
    state->predictedDisplayPeriod = s->pace.Period();
    state->shouldRender = s->shouldRender ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
}

XrResult End(XrSession session, const XrFrameEndInfo* info, bool shouldRender) {
    const SessionPtr s = Own(session);
    if (!s || !info) return XR_ERROR_HANDLE_INVALID;
    const FramePtr f = std::make_shared<Frame>();
    f->at = s->at;
    f->stepNs = s->beforeNs > 0 ? s->startNs - s->beforeNs : 0;
    f->flow = Cfg().framegenFlow;
    f->sharp = Cfg().framegenSharp;
    f->head = Cfg().framegenHead && !g.poseFrozen;
    bool whole = f->kept.Copy(*info);
    {
        std::lock_guard lock(g.m);
        if (XR_FAILED(s->error)) return s->error;
        f->kept.EachChain([&](XrSwapchain h) {
            const ChainPtr c = s->Of(h);
            if (!c || c->released < 0) {
                whole = false;
                f->kept.info.layerCount = 0;
                return;
            }
            c->published = c->released;
            if (std::none_of(f->uses.begin(), f->uses.end(), [&](const Frame::Use& u) { return u.chain == c; }))
                f->uses.push_back({c, c->released});
        });
        for (int k = 0; k < kImages && f->views < 0; ++k)
            if (!s->AnyFrame([&](const Frame& o) { return o.views == k; })) f->views = k;
    }
    if (!whole && !std::exchange(g.layerLogged, true))
        Log("Frame generation: a frame has a layer that is not shown (another type, or a swapchain without an image)");
    {
        const clones::RawScope ours;
        if (g_wantsInputs && shouldRender && !g_broken) Protect("inputs", [&] { TakePicture(*s, *f); });
        f->done = s->dev.GameSignal();
    }
    if (!f->moves) f->views = -1;
    for (int e = 0; e < 2; ++e)
        if (const XrPosef* p = PoseOf(*f, e)) f->place[e] = p->position;
    g.realTime = f->at.time;
    ++g_gameTotal;

    std::lock_guard lock(g.m);
    if (s->ready && s->pace.Now().index < f->at.due) f->ready = s->pace.Now().index;
    ++g.stats.game;
    FeedAutomatic(ClockNs(), s->pace.Period());
    s->pending.push_back(f);
    if (s->pending.size() > kPendingMax) {
        s->pending.pop_front();
        ++g.stats.unseen;
    }
    return std::exchange(s->refused, XR_SUCCESS);
}

// ---------------------------------------------------------------- the stand-in images

namespace {

// By the presenter while its frames go on, else here.
void Order(Session& s, ChainOrder& o) {
    std::unique_lock lock(g.m);
    const Api api = g.api;
    if (s.running) {
        s.order = &o;
        s.changed.wait_for(lock, std::chrono::milliseconds(kChainWaitMs), [&] { return o.done || (!s.running && !o.taken); });
        if (o.taken) s.changed.wait(lock, [&] { return o.done; });
        if (o.done) return;
        s.order = nullptr;
        if (s.running) Log("Frame generation: no frame of the runtime's for %d ms; a swapchain is made without one", kChainWaitMs);
    }
    lock.unlock();
    MakeOrder(s.h, api, o);
}

}  // namespace

bool CreateSwapchain(XrSession session, const XrSwapchainCreateInfo* info, XrSwapchain* chain, XrResult& result) {
    const SessionPtr s = Own(session);
    if (!s || !info || !chain) return false;
    const auto c = std::make_shared<Chain>();
    result = XR_ERROR_FEATURE_UNSUPPORTED;
    if (info->arraySize != 1 || info->faceCount != 1 || info->sampleCount != 1) {
        Log("Frame generation: no stand-in for a swapchain of %u slices, %u faces, %u samples", info->arraySize,
            info->faceCount, info->sampleCount);
        return true;
    }
    XrSwapchainCreateInfo ci = *info;
    ci.usageFlags |= XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ChainOrder order;
    order.info = &ci;
    Order(*s, order);
    result = order.result;
    if (XR_FAILED(result)) return true;
    c->h = *chain = order.h;
    c->real = std::move(order.images);
    c->format = (DXGI_FORMAT)info->format;
    c->width = info->width;
    c->height = info->height;
    c->images.resize(info->createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT ? 1 : kImages);
    uint64_t bytes = 0;
    for (Chain::Image& i : c->images) {
        if (XR_SUCCEEDED(result) && !s->dev.Make(c->width, c->height, c->format, true, i.tex)) result = XR_ERROR_OUT_OF_MEMORY;
        bytes += i.tex.bytes;
    }
    Log("Frame generation: swapchain %p (%u x %u, format %d, %zu images): %zu stand-ins, %.1f MB: %d", (void*)c->h, c->width,
        c->height, (int)c->format, c->real.size(), c->images.size(), (double)bytes / 1048576.0, (int)result);
    if (XR_FAILED(result)) {
        g.api.destroySwapchain(c->h);
        *chain = XR_NULL_HANDLE;
        return true;
    }
    std::lock_guard lock(g.m);
    s->chains.push_back(c);
    return true;
}

bool DestroySwapchain(XrSwapchain chain, XrResult& result) {
    const SessionPtr s = Own();
    if (!s) return false;
    {
        std::lock_guard lock(g.m);
        const ChainPtr c = s->Of(chain);
        if (!c) return false;
        std::erase(s->chains, c);
        s->goneChains.push_back(c);
    }
    result = XR_SUCCESS;
    if (!s->thread.joinable()) Bury(*s, g.api, true);
    return true;
}

bool DestroySpace(XrSpace space) {
    const SessionPtr s = Own();
    if (!s || !s->thread.joinable()) return false;
    std::lock_guard lock(g.m);
    if (!s->AnyFrame([&](const Frame& f) { return f.kept.Uses(space); })) return false;
    s->goneSpaces.push_back(space);
    return true;
}

bool EnumerateImages(XrSwapchain chain, uint32_t capacity, uint32_t* count, XrSwapchainImageBaseHeader* images,
                     XrResult& result) {
    const SessionPtr s = Own();
    const ChainPtr c = s ? s->Of(chain) : nullptr;
    if (!c || !count) return false;
    *count = (uint32_t)c->images.size();
    result = XR_SUCCESS;
    if (!capacity) return true;
    if (capacity < *count) {
        result = XR_ERROR_SIZE_INSUFFICIENT;
        return true;
    }
    auto* to = reinterpret_cast<XrSwapchainImageD3D11KHR*>(images);
    for (uint32_t i = 0; i < *count; ++i) to[i].texture = c->images[i].tex.game.Get();
    return true;
}

bool Acquire(XrSwapchain chain, uint32_t* index, XrResult& result) {
    const SessionPtr s = Own();
    if (!s || !index) return false;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->Of(chain);
    if (!c) return false;
    result = c->acquired >= 0 ? XR_ERROR_CALL_ORDER_INVALID : XR_SUCCESS;
    if (XR_FAILED(result)) return true;
    // Never the one in the game's last frame, which the presenter may keep for long.
    for (int i = 0; i < (int)c->images.size(); ++i)
        if (i != c->published && (c->acquired < 0 || !s->Uses(c.get(), i))) c->acquired = i;
    if (c->acquired < 0) c->acquired = 0;
    *index = (uint32_t)c->acquired;
    return true;
}

bool WaitImage(XrSwapchain chain, XrResult& result) {
    const SessionPtr s = Own();
    if (!s) return false;
    std::unique_lock lock(g.m);
    const ChainPtr c = s->Of(chain);
    if (!c) return false;
    result = c->acquired < 0 ? XR_ERROR_CALL_ORDER_INVALID : XR_SUCCESS;
    if (XR_FAILED(result)) return true;
    const int64_t from = ClockNs();
    const auto unused = [&] { return !s->running || !s->Uses(c.get(), c->acquired); };
    if (!unused()) {
        // The graphics card goes on with the frame meanwhile. One that is done by then was held up, not slow.
        const uint64_t drawn = s->dev.GameSignal();
        s->changed.wait_for(lock, std::chrono::milliseconds(kImageWaitMs), unused);
        if (!s->ready && s->dev.GameDone() >= drawn) s->ready = s->pace.Now().index;
    }
    const int64_t held = ClockNs() - from;
    g.heldNs += held;
    g.stats.imageWait.Add(held);
    const uint64_t read = c->images[c->acquired].tex.read;
    lock.unlock();
    s->dev.GameWaits(read);
    return true;
}

bool Release(XrSwapchain chain, XrResult& result) {
    const SessionPtr s = Own();
    if (!s) return false;
    std::lock_guard lock(g.m);
    const ChainPtr c = s->Of(chain);
    if (!c) return false;
    result = c->acquired < 0 ? XR_ERROR_CALL_ORDER_INVALID : XR_SUCCESS;
    if (XR_FAILED(result)) return true;
    c->released = std::exchange(c->acquired, -1);
    c->images[c->released].content = ++c->contents;
    return true;
}

// ---------------------------------------------------------------- the rest of the mod

int FramesPerGameFrame() { return std::max(g_framesPerGameFrame.load(), ovr::FramesPerGameFrame()); }

void Totals(uint64_t& game, uint64_t& shown) {
    uint64_t vrGame = 0, vrShown = 0;
    ovr::Totals(vrGame, vrShown);
    game = g_gameTotal.load() + vrGame;
    shown = g_shownTotal.load() + vrShown;
}

bool WantsInputs() { return g_wantsInputs.load() || ovr::WantsInputs(); }

void NoteGpuMs(double ms) { g_gpuMs = ms; }

double GameGpuMs() { return g_gpuMs.load(); }

bool PoseFrozen() { return g.poseFrozen; }

std::filesystem::path TakeCapture() {
    std::lock_guard lock(g.m);
    return std::exchange(g.capture, {});
}

void OnFrame(bool openXrPath, bool layerLoaded, bool poseFrozen) {
    static bool logged = false;
    g.poseFrozen = poseFrozen;
    static bool keyDown = false;
    const Config& c = Cfg();
    const bool down = c.framegenCaptureKey && (GetAsyncKeyState(c.framegenCaptureKey) & 0x8000) &&
                      (!c.testKeyMod || (GetAsyncKeyState(c.testKeyMod) & 0x8000));
    if (down && !std::exchange(keyDown, down)) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t name[64];
        swprintf_s(name, L"framegen_%04d%02d%02d_%02d%02d%02d.fgc", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        if (FramesPerGameFrame() != 2 || !c.FramegenWarps())
            hud::ShowNotice(L"Frames not saved: frame generation is off", 2000);
        else
            CaptureTo(BaseDir() / L"shots" / name);
    }
    keyDown = down;
    const FramegenMode mode = c.framegenMode;
    const bool blocked = mode != FramegenMode::Off && openXrPath && !layerLoaded;
    if (blocked && !logged) Log("Frame generation: off: the mod's OpenXR layer is not loaded ([runtime] openxr_layer)");
    if (blocked && !logged && mode != FramegenMode::Repeat)
        diag::Report(diag::Level::Warning, "framegen-path", "Frame generation is on, but on OpenXR it needs the mod's OpenXR "
                     "layer ([runtime] openxr_layer=1). The game runs at its own rate.");
    logged = blocked;
}

void CaptureTo(const std::filesystem::path& file) {
    std::lock_guard lock(g.m);
    g.capture = file;
}

}  // namespace qvfr::framegen
