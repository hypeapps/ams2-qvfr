// Frame generation 2x on the OpenXR path: see framegen.h. The pacing is framegen_pacer.h; here are the worker for the
// early wait, the copy of the game's last frame, the conditions and the log.
//
// The worker, sleepUntil and the copy of the layers are ported from Sim-QVFR (src/layer/framegen.cpp), PolyForm
// Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "framegen.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "common.h"
#include "framegen_pacer.h"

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
};
State& g = *new State;  // never destroyed: the worker may outlive the DLL's statics
std::atomic<int> g_framesPerGameFrame{1};

double Ms(int64_t ns) { return (double)ns / 1e6; }

void LogStats(const char* why) {
    const double now = NowMs();
    const double sec = (now - g.windowMs) / 1000.0;
    g.windowMs = now;
    const bool on = std::exchange(g.windowOn, false);
    const Pacer::Stats s = g.pacer.Take();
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
}

Block Decided() {
    Guards c;
    c.wanted = Cfg().framegenRepeat;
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
    if (!c.started) return Block::Starting;
    if (!c.sameThread) return Block::OtherThread;
    return Block::None;
}

const char* BlockText(Block b) {
    switch (b) {
        case Block::None:
            return "on, 2x: the game at half the refresh, its last frame shown again in every slot between";
        case Block::Off: return "off ([framegen] mode=off)";
        case Block::VectorXr: return "off: VectorXR's OpenXR layer is in the process";
        case Block::SimQvfr: return "off: Sim-QVFR is in the process";
        case Block::Stopped: return "off: the mod's diagnostics stopped after a fault";
        case Block::Starting: return "waiting for the session's first frame";
        case Block::OtherThread:
            return "off: the game waits for, begins and ends its frames on different threads";
        case Block::Failed: return "off for this session: the runtime refused the inserted frames";
    }
    return "off";
}

void SetApi(const Api& api) {
    std::lock_guard lock(g.m);
    g.api = api;
}

XrResult Wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, XrTime& insertedTime) {
    insertedTime = 0;
    std::unique_lock lock(g.m);
    g.session = session;
    g.waitThread = GetCurrentThreadId();
    if (g.windowMs == 0) g.windowMs = NowMs();
    const Block b = state && g.api.begin && g.api.end ? Decided() : Block::Off;
    Show(b);
    g.armed = b == Block::None;
    g_framesPerGameFrame = g.armed ? 2 : 1;
    MaybeLogStats();
    if (!g.armed && !g.pacer.Pending()) {
        g.pacer.Drop();
        const PFN_xrWaitFrame wait = g.api.wait;
        lock.unlock();
        const XrResult r = wait(session, info, state);
        lock.lock();
        if (XR_SUCCEEDED(r) && state) g.pacer.NotePeriod(state->predictedDisplayPeriod);
        return r;
    }
    g.windowOn |= g.armed;
    Pacer::Waited w;
    const XrResult r = g.pacer.Wait(g.armed, RuntimeFor(session, info), *state, w);
    insertedTime = w.insertedTime;
    if (w.kind == Pacer::Kind::Missed && g.missLogs++ < kMissLogs)
        Log("Frame generation: missed slot: the runtime's next display time %.2f refreshes past the game's last frame's, "
            "the game held %.2f ms to its wake-up",
            w.periodsAhead, Ms(w.throttledNs));
    return r;
}

void Began(XrSession session, XrResult result) {
    std::lock_guard lock(g.m);
    g.beginThread = GetCurrentThreadId();
    g.pacer.Began(result, g.armed && session == g.session, RuntimeFor(session, nullptr));
}

void Ended(XrSession session, const XrFrameEndInfo* submitted, XrResult result, bool shouldRender) {
    std::lock_guard lock(g.m);
    if (!submitted) return;
    if (XR_SUCCEEDED(result)) NoteThreads(GetCurrentThreadId());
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
    g.armed = g.otherThreadSeen = g.firstLogged = false;
    g.sameThreadFrames = 0;
    g.waitThread = g.beginThread = 0;
    g_framesPerGameFrame = 1;
}

void SwapchainGone(XrSwapchain chain) {
    std::lock_guard lock(g.m);
    if (g.pacer.Kept() && g.kept.Uses(chain)) g.pacer.Drop();
}

void SpaceGone(XrSpace space) {
    std::lock_guard lock(g.m);
    if (g.pacer.Kept() && g.kept.Uses(space)) g.pacer.Drop();
}

int FramesPerGameFrame() { return g_framesPerGameFrame.load(); }

void CheckPath(bool openXrPath, bool layerLoaded) {
    static bool logged = false;
    const bool blocked = Cfg().framegenRepeat && (!openXrPath || !layerLoaded);
    if (blocked && !logged)
        Log("Frame generation: off: %s", !openXrPath ? "it works only with [runtime] path=openxr"
                                                     : "the mod's OpenXR layer is not loaded ([runtime] openxr_layer)");
    logged = blocked;
}

}  // namespace qvfr::framegen
