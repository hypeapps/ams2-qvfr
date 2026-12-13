// --framegen: frame generation's pacing without the game, a headset or a runtime.
//   RunPacer:  the state machine (framegen_pacer.h) against a fake runtime on a virtual clock that keeps OpenXR's rules
//              (its xrWaitFrame needs the frame before begun and holds until the next slot's wake-up, a late caller gets
//              the next slot it can still make; xrBeginFrame needs a wait before it, xrEndFrame a begin).
//   RunAuto:   Automatic (framegen_auto.h) on made-up times.
//   RunFramegenPicture: framegen.cpp with the generated frames on a WARP device (framegen_picture_smoke.cpp).
//   RunModule: framegen.cpp with its worker thread against the fake runtime in real time (framegen_fake.h).
// The same through the proxy DLL's OpenXR layer: RunXrFramegen (xr_smoke.cpp).
//
// The virtual runtime, the pacing and Automatic's scenarios are ported from Sim-QVFR (tests/framegen_test.cpp), PolyForm Noncommercial
// License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <windows.h>

#include <openxr/openxr.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "../proxy/common.h"
#include "../proxy/framegen.h"
#include "../proxy/framegen_auto.h"
#include "../proxy/framegen_pacer.h"
#include "framegen_fake.h"
#include "xr_smoke.h"

int RunFramegenPicture();  // framegen_picture_smoke.cpp

namespace {

using qvfr::framegen::Automatic;
using qvfr::framegen::Block;
using qvfr::framegen::Guards;
using qvfr::framegen::Pacer;

int g_failures = 0;

void Check(bool ok, const std::string& what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

constexpr int64_t kPeriod = 13'888'889;  // 72 Hz

// Display slot j: woken at j x P, shown at j x P + 2P.
struct VirtualRuntime {
    int64_t now = 0;
    int64_t lastSlot = -1;
    bool waited = false, begun = false;
    int violations = 0;
    int waits = 0, begins = 0, ends = 0;
    std::vector<XrTime> shown;      // the display times of the frames taken, in order
    std::vector<bool> inserted;     // ... and whether the layer inserted it
    int failWait = -1, failBegin = -1, failEnd = -1;  // that call (from 1) fails
    bool shouldRender = true;
    bool skippedReturnsAtCall = false;  // a wait that skips a slot returns at once, before that slot's wake-up
    int64_t earlyStart = -1;
    int earlyStarts = 0;

    XrResult WaitAt(int64_t callTime, XrFrameState& s, int64_t& returned) {
        ++waits;
        if (waited) ++violations;
        if (waits == failWait) {
            returned = callTime;
            return XR_ERROR_SESSION_LOST;
        }
        int64_t j = lastSlot + 1;
        while (callTime > j * kPeriod + kPeriod / 2) ++j;
        returned = skippedReturnsAtCall && j > lastSlot + 1 ? callTime : std::max(callTime, j * kPeriod);
        lastSlot = j;
        waited = true;
        s.predictedDisplayTime = j * kPeriod + 2 * kPeriod;
        s.predictedDisplayPeriod = kPeriod;
        s.shouldRender = shouldRender ? XR_TRUE : XR_FALSE;
        return XR_SUCCESS;
    }
    XrResult Wait(XrFrameState& s) {
        if (earlyStart >= 0) ++violations;  // two waits in flight
        int64_t returned = now;
        const XrResult r = WaitAt(now, s, returned);
        now = std::max(now, returned);
        return r;
    }
    void StartEarly() {
        if (earlyStart >= 0 || waited) ++violations;
        earlyStart = now;
        ++earlyStarts;
    }
    XrResult JoinEarly(XrFrameState& s, int64_t& returned) {
        if (earlyStart < 0) {
            ++violations;
            return XR_ERROR_RUNTIME_FAILURE;
        }
        const XrResult r = WaitAt(earlyStart, s, returned);
        earlyStart = -1;
        now = std::max(now, returned);
        return r;
    }
    XrResult Begin() {
        if (++begins == failBegin) return XR_ERROR_RUNTIME_FAILURE;
        if (!waited) ++violations;
        waited = false;
        begun = true;
        now += 100'000;
        return XR_SUCCESS;
    }
    XrResult End(XrTime displayTime, bool ins) {
        ++ends;
        if (!begun) ++violations;
        begun = false;
        if (ends == failEnd) return XR_ERROR_LAYER_INVALID;
        shown.push_back(displayTime);
        inserted.push_back(ins);
        now += 200'000;
        return XR_SUCCESS;
    }
};

struct Run {
    VirtualRuntime rt;
    Pacer pacer{[this] { return rt.now; }};
    Pacer::Runtime calls;
    std::vector<Pacer::Kind> kinds;
    int gameErrors = 0;
    int tooEarly = 0;  // the game's frames started before their slot's wake-up

    explicit Run(bool early = true) {
        calls.wait = [this](XrFrameState& s) { return rt.Wait(s); };
        calls.begin = [this] { return rt.Begin(); };
        calls.endInserted = [this](XrTime t) { return rt.End(t, true); };
        if (early) {
            calls.startWait = [this] { rt.StartEarly(); };
            calls.joinWait = [this](XrFrameState& s, int64_t& returned) { return rt.JoinEarly(s, returned); };
        }
    }
    // One frame of the game: its xrWaitFrame, `beforeBeginNs` of work, its begin, `workNs` of work, its end.
    void Frame(int64_t workNs, bool armed = true, int64_t beforeBeginNs = 0, bool kept = true) {
        XrFrameState s{XR_TYPE_FRAME_STATE};
        Pacer::Waited w;
        const XrResult r = pacer.Wait(armed, calls, s, w);
        kinds.push_back(w.kind);
        if (XR_FAILED(r)) {
            ++gameErrors;
            return;
        }
        if (rt.now < s.predictedDisplayTime - 2 * kPeriod - 100'000) ++tooEarly;
        rt.now += beforeBeginNs;
        const XrResult b = rt.Begin();
        if (XR_FAILED(b)) {
            ++gameErrors;
            return;
        }
        pacer.Began(b, armed, calls);
        rt.now += workNs;
        const XrResult e = rt.End(s.predictedDisplayTime, false);
        pacer.RealEnded(e, s.predictedDisplayTime, kept && s.shouldRender);
    }
    void Frames(int n, int64_t workNs, bool armed = true) {
        for (int i = 0; i < n; ++i) Frame(workNs, armed);
    }
    bool EverySlot() const {
        for (size_t i = 1; i < rt.shown.size(); ++i)
            if (rt.shown[i] - rt.shown[i - 1] != kPeriod) return false;
        return !rt.shown.empty();
    }
    bool Increasing() const {
        for (size_t i = 1; i < rt.shown.size(); ++i)
            if (rt.shown[i] <= rt.shown[i - 1]) return false;
        return true;
    }
    bool Alternating() const {
        for (size_t i = 1; i < rt.inserted.size(); ++i)
            if (rt.inserted[i] == rt.inserted[i - 1]) return false;
        return true;
    }
    bool Clean() const { return rt.violations == 0 && gameErrors == 0; }
};

void RunPacer() {
    using K = Pacer::Kind;
    printf(" the state machine on a virtual clock (72 Hz)\n");
    for (const int tenths : {3, 9, 13, 18, 19}) {
        Run run;
        run.Frames(200, kPeriod * tenths / 10);
        const Pacer::Stats& s = run.pacer.Now();
        const std::string at = "a frame of " + std::to_string(tenths) + "/10 of a refresh: ";
        Check(run.Clean(), at + "wait, begin and end in order, no errors");
        Check(run.EverySlot() && run.Alternating() && s.real == 200 && s.inserted == 199 && s.missed == 0,
              at + "every slot filled once, the game's and the inserted frames in turn");
        Check(s.refreshes == 398 && s.empty == 0 &&
                  std::abs(s.interval.sum / (int64_t)s.interval.count - 2 * kPeriod) < kPeriod / 50,
              at + "the game at half the refresh, no refresh without a frame in the counters");
        Check(run.tooEarly == 0 && run.rt.earlyStarts == 200 && s.early == 199, at + "every slot's wait on the worker");
    }
    {
        Run run(false);
        run.Frames(100, kPeriod * 13 / 10);
        Check(run.Clean() && run.EverySlot() && run.Alternating() && run.pacer.Now().early == 0,
              "without the worker, 13/10: every slot filled, the order kept");
    }
    {
        Run run;
        for (int i = 0; i < 100; ++i) run.Frame(i % 7 == 3 ? kPeriod * 26 / 10 : kPeriod * 13 / 10);
        const Pacer::Stats& s = run.pacer.Now();
        Check(run.Clean() && run.Increasing() && s.missed + s.empty > 0 && s.inserted + s.missed == 99,
              "some frames over two refreshes: slots missed, the display times only move on");
        Check(s.empty > 0 && s.real + s.inserted + s.empty == s.refreshes + 1,
              "the refreshes without a frame are in the counters");
    }
    {
        Run run;
        run.rt.skippedReturnsAtCall = true;
        int64_t slept = 0;
        run.calls.sleepUntil = [&](int64_t until) {
            slept += std::max<int64_t>(0, until - run.rt.now);
            run.rt.now = std::max(run.rt.now, until);
        };
        for (int i = 0; i < 200; ++i) run.Frame(kPeriod * 3 / 10, true, i >= 30 && i % 10 == 5 ? kPeriod * 16 / 10 : 0);
        const Pacer::Stats& s = run.pacer.Now();
        Check(run.Clean() && s.missed >= 10 && s.throttled.count == s.missed && slept > 0 && run.tooEarly == 0,
              "a runtime that hands back a skipped slot at once: the game held to that slot's wake-up");
    }
    {
        Run run;
        run.Frames(3, kPeriod);
        run.rt.shouldRender = false;
        run.Frames(4, kPeriod);
        Check(run.Clean() && run.kinds[3] == K::PassThrough && run.kinds[4] == K::Joined && run.pacer.Now().inserted == 2,
              "shouldRender false: the slot's state goes to the game, nothing inserted");
        run.rt.shouldRender = true;
        run.Frames(4, kPeriod);
        Check(run.Clean() && run.kinds.back() == K::Inserted, "shouldRender true again: frames inserted again");
    }
    {
        Run run;
        run.rt.failWait = 4;  // 1 the game's, 2 the slot's, 3 the game's, 4 the slot's
        run.Frames(5, kPeriod);
        Check(run.Clean() && run.kinds[2] == K::PassThrough && run.kinds[3] == K::Inserted &&
                  run.pacer.Now().waitErrors == 1,
              "a failed wait for the slot: the game gets a wait of its own, no error; then inserted again");
    }
    {
        Run run;
        run.rt.failBegin = 2;
        run.Frames(4, kPeriod);
        Check(run.Clean() && run.kinds[1] == K::PassThrough && run.kinds[2] == K::Inserted &&
                  run.pacer.Now().beginErrors == 1,
              "a failed begin for the slot: its state goes to the game, the order kept");
    }
    {
        Run run;
        run.rt.failEnd = 2;
        run.Frames(4, kPeriod);
        Check(run.Clean() && run.pacer.Now().endErrors == 1 && run.pacer.Now().empty == 1 && !run.pacer.GaveUp(),
              "one inserted frame refused: its refresh counted as without a frame, 2x stays");
    }
    {
        Run run;
        run.calls.endInserted = [&](XrTime t) {
            run.rt.End(t, true);
            return XR_ERROR_LAYER_INVALID;
        };
        run.Frames(10, kPeriod);
        Check(run.Clean() && run.pacer.GaveUp() && run.pacer.Now().endErrors == Pacer::kFailLimit &&
                  run.kinds.back() == K::Real && !run.pacer.Pending(),
              "three inserted frames refused in a row: given up, the game's waits go to the runtime again");
        run.pacer.Reset();
        Check(!run.pacer.GaveUp(), "a new session tries again");
    }
    {
        Run run;
        run.Frames(4, kPeriod);
        run.Frame(kPeriod, false);
        Check(run.kinds.back() == K::Joined, "turned off with an early wait pending: its state is the game's");
        run.Frames(4, kPeriod / 2, false);
        Check(run.Clean() && run.kinds.back() == K::Real && run.rt.earlyStart < 0, "off: the runtime's waits as they are");
        run.Frames(4, kPeriod);
        Check(run.Clean() && run.kinds.back() == K::Inserted && run.Increasing(), "on again: frames inserted again");
    }
    {
        Run run;
        for (int i = 0; i < 4; ++i) run.Frame(kPeriod, true, 0, i != 2);
        Check(run.Clean() && run.kinds[3] == K::Joined && run.pacer.Now().notKept == 1,
              "a frame that cannot be repeated: the early wait's state is the game's");
        const bool pending = run.pacer.Pending(), drained = run.pacer.Drain(run.calls);
        Check(pending && drained && run.rt.earlyStart < 0 && !run.pacer.Pending() && !run.pacer.Kept() &&
                  !run.pacer.Drain(run.calls),
              "the session's end: the pending wait joined once, nothing kept");
    }
    {
        // The game waits for and begins a frame, then for another without ending the first.
        Run run;
        run.Frames(3, kPeriod);
        XrFrameState s{XR_TYPE_FRAME_STATE};
        Pacer::Waited w;
        run.pacer.Wait(true, run.calls, s, w);
        run.pacer.Began(run.rt.Begin(), true, run.calls);
        run.Frame(kPeriod);
        Check(run.Clean() && run.kinds.back() == K::Joined, "a frame begun and never ended: nothing inserted after it");
        run.Frame(kPeriod);
        Check(run.Clean() && run.kinds.back() == K::Inserted, "... then inserted again");
    }
    {
        // The slot's picture: asked for once per inserted frame, before its xrBeginFrame, for its display time.
        Run run;
        std::vector<XrTime> made;
        int begunFirst = 0;
        run.calls.prepare = [&](XrTime t) {
            made.push_back(t);
            begunFirst += !run.rt.waited || run.rt.begun;
            run.rt.now += 400'000;
        };
        run.Frames(50, kPeriod * 13 / 10);
        run.rt.shouldRender = false;
        run.Frames(3, kPeriod);
        run.rt.shouldRender = true;
        run.Frames(5, kPeriod, false);
        std::vector<XrTime> shown;
        for (size_t i = 0; i < run.rt.shown.size(); ++i)
            if (run.rt.inserted[i]) shown.push_back(run.rt.shown[i]);
        Check(run.Clean() && begunFirst == 0 && made == shown && made.size() == 49,
              "the picture is made once per inserted frame, before its xrBeginFrame and for its display time, else never");
    }
    {
        // coverLate with a runtime that hands a skipped slot's state back at once.
        Run run;
        run.rt.skippedReturnsAtCall = true;
        run.pacer.coverLate = true;
        for (int i = 0; i < 200; ++i) run.Frame(kPeriod * 3 / 10, true, i >= 10 && i % 10 == 5 ? kPeriod * 16 / 10 : 0);
        const Pacer::Stats& s = run.pacer.Now();
        Check(run.Clean() && run.Increasing() && s.missed == 0 && s.covered >= 15 && s.inserted == 199,
              "late frames covered: the slot two refreshes on is filled too (" + std::to_string(s.covered) +
                  " times), none missed");
    }
    {
        Run run(false);  // an early wait would still have had its slot in time
        run.pacer.coverLate = true;
        for (int i = 0; i < 50; ++i) run.Frame(i % 10 == 5 ? kPeriod * 36 / 10 : kPeriod * 13 / 10);
        const Pacer::Stats& s = run.pacer.Now();
        Check(run.Clean() && run.Increasing() && s.covered == 0 && s.missed == 5,
              "... a stall past 2.5 refreshes: the slot is the game's as before");
    }
    {
        // A game that never makes two refreshes: 2.6 of them per frame.
        Run run;
        run.pacer.coverLate = true;
        run.Frames(100, kPeriod * 26 / 10);
        const Pacer::Stats& s = run.pacer.Now();
        Check(run.Clean() && run.Increasing() && s.inserted + s.missed == 99,
              "... a game slower than half the refresh: the order kept, " + std::to_string(s.inserted) + " of 99 slots filled");
    }
}

// Automatic on made-up times at 72 Hz: at 2x the game's frames come every two refreshes, at the full rate every `full`.
struct AutoRun {
    Automatic a;
    int64_t now = 0;
    int switches = 0;
    void Frame(int64_t interval, int64_t cpu, int64_t gpu, int64_t period = kPeriod) {
        now += interval;
        switches += a.Frame(now, period, interval, cpu, gpu).happened;
    }
    void Frames(int n, int64_t full, int64_t cpu, int64_t gpu) {
        for (int i = 0; i < n; ++i) Frame(a.Now() == Automatic::Mode::TwoX ? 2 * kPeriod : full, cpu, gpu);
    }
    bool Full() const { return a.Now() == Automatic::Mode::Full; }
};

void RunAuto() {
    constexpr int64_t kMs = 1'000'000;
    printf(" Automatic on made-up times (72 Hz)\n");
    {
        AutoRun r;
        r.Frames(170, kPeriod, 6 * kMs, 7 * kMs);  // 4.7 s
        const bool held = !r.Full();
        r.Frames(72 * 30, kPeriod, 6 * kMs, 7 * kMs);
        const Automatic::Time t = r.a.TakeTime();
        Check(held && r.Full() && r.switches == 1,
              "a light game: the full rate after the hold, and it stays there while it holds it");
        Check(t.switches == 1 && t.twoXSeconds > 4.9 && t.twoXSeconds < 5.2 &&
                  std::abs(t.twoXSeconds + t.fullSeconds - (double)r.now / 1e9) < 0.05 && r.a.TakeTime().switches == 0,
              "... the time in each mode adds up");
    }
    {
        AutoRun cpu, gpu;
        cpu.Frames(72 * 60, kPeriod, 12 * kMs, 9 * kMs);
        gpu.Frames(72 * 60, kPeriod, 6 * kMs, 12 * kMs);
        Check(!cpu.Full() && !gpu.Full() && cpu.switches + gpu.switches == 0,
              "a heavy game, on the CPU or on the GPU: stays at 2x (it goes back under 11.7 ms of 13.9)");
    }
    {
        AutoRun r;
        r.Frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        const bool full = r.Full();
        r.Frames(1, 2 * kPeriod, 6 * kMs, 6 * kMs);
        r.Frames(20, kPeriod, 6 * kMs, 6 * kMs);
        Check(full && r.Full() && r.switches == 1, "a single missed refresh does not switch");
        r.Frames(3, 2 * kPeriod, 6 * kMs, 6 * kMs);
        Check(!r.Full() && r.switches == 2, "missed refreshes in a row: 2x at once");
    }
    {
        AutoRun r;
        r.Frames(72 * 120, 2 * kPeriod, 8 * kMs, 8 * kMs);
        Check(r.switches >= 2 && r.switches <= 14,
              "a game that fits only at 2x: the tries get rarer, " + std::to_string(r.switches) + " changes in 4 minutes");
        while (r.Full()) r.Frames(1, 2 * kPeriod, 8 * kMs, 8 * kMs);
        r.a.belowShare = 0.55;
        r.a.headroomShare = 0.10;
        r.a.SettingsChanged();
        const int64_t changed = r.now;
        while (!r.Full() && r.now - changed < 30'000 * kMs) r.Frames(1, kPeriod, 8 * kMs, 8 * kMs);
        Check(r.Full() && r.now - changed < 7'000 * kMs, "... a changed setting is tried after the hold, not the minute");
    }
    {
        AutoRun r;
        r.Frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        const bool full = r.Full();
        for (int i = 0; i < 200; ++i) r.Frame(7 * kPeriod, 90 * kMs, 9 * kMs);
        Check(full && r.Full() && r.switches == 1, "a loading screen switches nothing");
    }
    {
        // A runtime that holds the game at half the refresh and reports twice the period.
        AutoRun r;
        r.Frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        const bool full = r.Full();
        for (int i = 0; i < 72 && r.Full(); ++i) r.Frame(2 * kPeriod, 15 * kMs, 15 * kMs, 2 * kPeriod);
        Check(full && !r.Full() && r.switches == 2, "half the refresh under a doubled period is not the full rate");
        for (int i = 0; i < 72 * 10; ++i) r.Frame(2 * kPeriod, 15 * kMs, 15 * kMs, 2 * kPeriod);
        Check(!r.Full() && r.switches == 2, "... and 15 ms do not fit that refresh");
        AutoRun slower;  // the headset changes from 90 to 72 Hz
        slower.Frame(11 * kMs, 6 * kMs, 6 * kMs, 11'111'111);
        slower.Frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        Check(slower.Full() && slower.switches == 1, "a headset set to a lower refresh: that one counts");
    }
    {
        // Off for a while, then on again: the hold and the window start over.
        AutoRun r;
        r.Frames(150, kPeriod, 6 * kMs, 6 * kMs);
        r.now += 36'000 * kMs;
        r.Frames(100, kPeriod, 6 * kMs, 6 * kMs);
        Check(!r.Full(), "turned on again: the frames from before do not count");
        r.Frames(72 * 5, kPeriod, 6 * kMs, 6 * kMs);
        Check(r.Full() && r.switches == 1, "... the full rate after its own hold");
    }
    {
        AutoRun r;
        r.a.belowShare = 0.83;
        r.Frames(72 * 10, kPeriod, 6 * kMs, 6 * kMs);
        r.Frames(3, 2 * kPeriod, 6 * kMs, 6 * kMs);
        r.Frames(7, kPeriod, 6 * kMs, 6 * kMs);
        const bool through = r.Full() && r.switches == 1;
        for (int i = 0; i < 72 && r.Full(); ++i) r.Frame(i % 4 == 0 ? 2 * kPeriod : kPeriod, 6 * kMs, 6 * kMs);
        Check(through && !r.Full() && r.switches == 2, "2x below 60 fps of 72: a dip rides through, a second under it does not");
    }
    {
        bool ok = true;
        for (const double below : {0.85, 0.90, 0.95})
            for (const double headroom : {0.10, 0.25, 0.50})
                for (int64_t need = 6 * kMs; need < 16 * kMs; need += kMs / 2) {
                    AutoRun r;
                    r.a.belowShare = below;
                    r.a.headroomShare = headroom;
                    r.Frames(72 * 20, kPeriod, need, need / 2);
                    ok &= r.Full() == ((double)need < (double)kPeriod / (below * (1 + headroom)));
                }
        Check(ok, "the full rate again with the need under a refresh / (below x (1 + headroom)), whatever the settings");
    }
}

// ---------------------------------------------------------------- framegen.cpp with its worker

FakeFrames* g_rt = nullptr;
const XrSession kSession = (XrSession)(uintptr_t)0x77;

XrResult XRAPI_CALL ApiWait(XrSession, const XrFrameWaitInfo*, XrFrameState* s) { return g_rt->Wait(s); }
XrResult XRAPI_CALL ApiBegin(XrSession, const XrFrameBeginInfo*) { return g_rt->Begin(); }
XrResult XRAPI_CALL ApiEnd(XrSession, const XrFrameEndInfo* info) { return g_rt->End(info); }

// The game's frames through the module, as xr_layer.cpp's hooks call it.
struct Game : FakeGame {
    int errors = 0, inserted = 0;
    bool endElsewhere = false;

    void Frame() {
        const XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState st{XR_TYPE_FRAME_STATE};
        XrTime ins = 0;
        XrResult r = qvfr::framegen::Wait(kSession, &wi, &st, ins);
        inserted += ins != 0;
        if (XR_FAILED(r)) {
            ++errors;
            return;
        }
        r = g_rt->Begin();
        errors += XR_FAILED(r);
        qvfr::framegen::Began(kSession, r, 0);
        Next(st.predictedDisplayTime);
        Work(13);
        auto end = [&] {
            const XrResult e = g_rt->End(&info);
            errors += XR_FAILED(e);
            qvfr::framegen::Ended(kSession, &info, e, st.shouldRender == XR_TRUE);
        };
        if (endElsewhere) std::thread(end).join();
        else end();
    }
    // The number of frames inserted among `n` of the game.
    int Frames(int n) {
        const int before = inserted;
        for (int i = 0; i < n; ++i) Frame();
        return inserted - before;
    }
};

void Mode(bool on) {
    qvfr::EditCfg([&](qvfr::Config& c) { c.framegenMode = on ? qvfr::FramegenMode::Repeat : qvfr::FramegenMode::Off; });
}

void EndSession() {
    qvfr::framegen::SessionEnding(kSession);
    g_rt->EndSession();
    qvfr::framegen::SessionGone();
}

void RunModule() {
    using namespace qvfr::framegen;
    printf(" the module with its worker thread, in real time (100 Hz)\n");
    FakeFrames& rt = *new FakeFrames;  // left to a worker that may still be in it at the exit
    g_rt = &rt;
    SetApi({ApiWait, ApiBegin, ApiEnd});
    Game game;
    auto clean = [&] { return rt.violations == 0 && rt.discarded == 0 && game.errors == 0; };

    Mode(false);
    std::string plain;
    for (int i = 0; i < 20; ++i) plain += "WBE";
    int n = game.Frames(20);
    Check(rt.order == plain && clean() && n == 0, "off: the runtime gets exactly the game's calls");
    Check(rt.lastWaitThread == GetCurrentThreadId() && FramesPerGameFrame() == 1, "off: the waits on the game's thread");

    rt.shown.clear();
    Mode(true);
    n = game.Frames(40);
    bool same = false;
    const int repeats = rt.Repeats(same);
    Check(clean(), "turned on while running: the order kept, no errors");
    Check(n >= 30 && (int)rt.shown.size() == 40 + n && FramesPerGameFrame() == 2,
          "on: " + std::to_string(n) + " frames inserted between 40 of the game");
    Check(same && repeats == n, "every inserted frame is the game's last one (poses, FOVs, overlay) at a later time");

    Mode(false);
    rt.order.clear();
    n = game.Frames(20);
    Check(clean() && n == 0 && (rt.order == plain || rt.order == plain.substr(1)) && FramesPerGameFrame() == 1,
          "turned off with an early wait in the runtime: the game gets that wait, then exactly its own calls");

    // What the kept frame shows goes away between the game's xrEndFrame and its next xrWaitFrame.
    Mode(true);
    auto insertedAfter = [&](auto&& gone) {
        game.Frames(3);
        gone();
        return game.Frames(1);
    };
    Check(insertedAfter([] { SwapchainGone((XrSwapchain)(uintptr_t)0xEE); SpaceGone((XrSpace)(uintptr_t)0xEF); }) == 1,
          "another swapchain and space destroyed: the frame is still inserted");
    Check(insertedAfter([&] { SwapchainGone(game.views[0].subImage.swapchain); }) == 0 &&
              insertedAfter([&] { SwapchainGone(game.quad.subImage.swapchain); }) == 0 &&
              insertedAfter([&] { SpaceGone(game.projection.space); }) == 0 &&
              insertedAfter([&] { SpaceGone(game.quad.space); }) == 0 && clean(),
          "a swapchain or a space of the kept frame destroyed: nothing inserted from it");
    XrCompositionLayerBaseHeader cylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    const XrCompositionLayerBaseHeader* quadLayer = game.layers[1];
    game.layers[1] = &cylinder;
    game.Frames(1);
    n = game.Frames(3);
    game.layers[1] = quadLayer;
    Check(n == 0 && clean(), "a layer of another type: those frames are not repeated");
    rt.shouldRender = false;
    game.Frames(2);
    n = game.Frames(5);
    rt.shouldRender = true;
    Check(n == 0 && clean(), "shouldRender false: nothing inserted");

    // OpenComposite's session restarts.
    game.Frames(5);
    EndSession();
    Check(clean() && FramesPerGameFrame() == 1, "xrEndSession: the early wait is back from the runtime before it");
    {
        const XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState st{XR_TYPE_FRAME_STATE};
        XrTime ins = 0;
        rt.order.clear();
        qvfr::framegen::Wait(kSession, &wi, &st, ins);
        Began(kSession, rt.Begin(), 0);
        Sleep(30);
        EndSession();
        Check(rt.order == "WB" && clean(), "a session with a frame begun and none ended: no wait of the layer's in it");
    }
    n = game.Frames(20);
    Check(n >= 10 && clean(), "the next session: on again");

    // Errors of the runtime.
    rt.order.clear();
    rt.failEarly = 1;
    game.Frames(10);
    Check(rt.Count('w') == 1 && clean(), "a failed early wait never reaches the game");
    rt.order.clear();
    rt.failRepeats = true;
    n = game.Frames(20);
    rt.failRepeats = false;
    Check(n == 0 && rt.Count('e') == Pacer::kFailLimit && clean() && FramesPerGameFrame() == 1,
          "the runtime refuses the inserted frames: " + std::to_string(rt.Count('e')) +
              " tries, then off for the session, the game without an error");
    EndSession();

    game.endElsewhere = true;
    n = game.Frames(20);
    Check(n == 0 && clean(), "the game's xrEndFrame on another thread: nothing inserted");
    game.endElsewhere = false;
    Check(game.Frames(60) == 0, "back on one thread: still off for a while");
    Check(game.Frames(60) > 0 && clean(), "... then on");
    EndSession();

    // A runtime that never returns the early wait must not hang the session's end. Last: off for good after it.
    game.Frames(5);
    {
        const XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState st{XR_TYPE_FRAME_STATE};
        XrTime ins = 0;
        qvfr::framegen::Wait(kSession, &wi, &st, ins);
        rt.hang = true;
        Began(kSession, rt.Begin(), 0);
    }
    const ULONGLONG t0 = GetTickCount64();
    SessionEnding(kSession);
    const ULONGLONG ms = GetTickCount64() - t0;
    SessionGone();
    Check(ms < 4000, "the session's end with a wait that does not come back: goes on after " + std::to_string(ms) + " ms");
    rt.Release();
    Sleep(100);
    Mode(false);
}

int InLog(const std::string& text) {
    std::ifstream f(qvfr::LogFile(), std::ios::binary);
    const std::string log((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    int n = 0;
    for (size_t at = 0; (at = log.find(text, at)) != std::string::npos; at += text.size()) ++n;
    return n;
}

void RunGuards() {
    printf(" the conditions\n");
    Guards c;
    Check(Decide(c) == Block::Off, "off unless asked for");
    c.wanted = c.started = c.sameThread = true;
    Check(Decide(c) == Block::None, "on when asked for and nothing is in the way");
    auto with = [&](bool Guards::*field, bool value) {
        Guards d = c;
        d.*field = value;
        return Decide(d);
    };
    Check(with(&Guards::vectorXr, true) == Block::VectorXr, "off with VectorXR's layer");
    Check(with(&Guards::simQvfr, true) == Block::SimQvfr, "off with Sim-QVFR in the process");
    Check(with(&Guards::stopped, true) == Block::Stopped, "off after a fault in the mod's diagnostics");
    Check(with(&Guards::failed, true) == Block::Failed, "off after the runtime refused the frames");
    Check(with(&Guards::started, false) == Block::Starting, "waits for the session's first frame");
    Check(with(&Guards::sameThread, false) == Block::OtherThread, "off with frames on different threads");
    c.warps = true;
    Check(Decide(c) == Block::None && with(&Guards::quadViews, false) == Block::NoQuadViews &&
              with(&Guards::image, false) == Block::NoImage && with(&Guards::vectors, false) == Block::NoVectors &&
              with(&Guards::fullRate, true) == Block::FullRate && with(&Guards::broken, true) == Block::Broken,
          "with generated frames: quad views, the track's image, its vectors, a game under the refresh, no fault");
    c.warps = false;
    const char* const line = "Frame generation: off: it works only with [runtime] path=openxr";
    qvfr::framegen::OnFrame(false, false, false);
    const bool silent = InLog(line) == 0;
    Mode(true);
    for (int i = 0; i < 3; ++i) qvfr::framegen::OnFrame(false, false, false);
    Check(silent && InLog(line) == 1, "path=openvr: one line with the reason, none while off");
    Mode(false);
}

}  // namespace

int RunFramegen() {
    printf("Frame generation's pacing\n");
    RunGuards();
    RunPacer();
    RunAuto();
    g_failures += RunFramegenPicture();
    RunModule();  // last: it ends with frame generation off for good
    printf("%s (%d failures)\n", g_failures ? "Frame generation test FAILED" : "Frame generation test OK", g_failures);
    return g_failures ? 1 : 0;
}
