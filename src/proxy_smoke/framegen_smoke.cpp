// --framegen: frame generation without the game, a headset or a runtime.
//   RunPace:   the timing (framegen_pace.h) with a made-up game and presenter on a virtual clock.
//   RunAuto:   Automatic (framegen_auto.h) on made-up times.
//   RunFramegenPicture: framegen.cpp with its presenter and two devices against a fake runtime
//              (framegen_picture_smoke.cpp).
// The same through the proxy DLL's OpenXR layer: RunXrFramegen (xr_smoke.cpp).
//
// Automatic's scenarios are ported from Sim-QVFR (tests/framegen_test.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

#include "../render/common.h"
#include "../proxy/ini_config.h"
#include "../proxy/framegen.h"
#include "../proxy/framegen_auto.h"
#include "../proxy/framegen_pace.h"
#include "xr_smoke.h"

int RunFramegenPicture();  // framegen_picture_smoke.cpp

namespace {

using qvfr::framegen::Automatic;
using qvfr::framegen::Block;
using qvfr::framegen::Guards;
using qvfr::framegen::MoveOn;
using qvfr::framegen::Pace;

int g_failures = 0;

void Check(bool ok, const std::string& what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

constexpr int64_t kPeriod = 13'888'889;  // 72 Hz

// A game on the pace, in refreshes: `cpu` of its thread, then at its end the image is asked for (two per swapchain), and
// `gpu` of the graphics card, which starts with half of the CPU time done. The presenter shows a frame in every slot.
struct PaceRun {
    struct Frame {
        Pace::Frame at;
        double done = 0;
        int64_t ready = 0;
    };
    struct Seen {
        int64_t frame = 0;  // its number
        int64_t past = 0;   // slots moved on, 0: as it is
        int64_t planned = 1;
        bool fresh = false;
    };
    Pace pace;
    int every = 2;
    std::function<double(int)> cpu, gpu;  // by the frame's number
    double now = 0, gpuFree = 0, free = 0;  // the game's thread is free at
    int64_t slot = 0, time = 100 * kPeriod;
    int number = 0, taken = -1;  // the frames started; the one shown
    bool inFrame = false;        // started, its image not there yet
    double cpuEnd = 0, start = 0;
    Frame current;
    std::deque<Frame> pending;
    std::vector<Seen> seen;

    void Started() {
        Frame f;
        f.at = pace.Start(every);
        start = now;
        cpuEnd = now + cpu(number);
        current = f;
        inFrame = true;
    }
    // The game from `now` to the next slot.
    void Game(double until) {
        for (;;) {
            if (!inFrame) {
                now = std::max(now, free);
                if (now >= until || !pace.Ready(every)) return;
                Started();
            }
            if (cpuEnd >= until) return;
            if (number >= 2 && taken < number - 1) {  // both images in use: the thread waits for the next slot
                if (!current.ready && std::max(start + (cpuEnd - start) / 2, gpuFree) + gpu(number) <= until)
                    current.ready = slot + 1;  // done but for the hold
                cpuEnd = std::max(cpuEnd, until);
                return;
            }
            const double g0 = std::max(start + (cpuEnd - start) / 2, gpuFree);
            current.done = gpuFree = std::max(g0 + gpu(number), cpuEnd);
            pending.push_back(current);
            ++number;
            inFrame = false;
            free = now = cpuEnd;
        }
    }
    void Slot(int64_t spanned = 1, int64_t periods = 1) {
        slot += spanned;
        time += spanned * kPeriod;
        pace.Tick(time, periods * kPeriod);
        now = std::max(now, (double)slot);
        for (Frame& f : pending)
            if (!f.ready && f.done <= (double)slot && f.at.due > slot) f.ready = slot;
        int take = -1;
        for (int i = 0; i < (int)pending.size(); ++i)
            if (pending[i].at.due <= slot && pending[i].done <= (double)slot + 0.4) take = i;
        if (take >= 0) {
            shownFrame = pending[take];
            taken += take + 1;
            pending.erase(pending.begin(), pending.begin() + take + 1);
            pace.Shown(shownFrame.at, shownFrame.ready ? shownFrame.ready : slot);
        }
        if (taken >= 0) {
            Seen s;
            s.frame = taken;
            s.past = slot - shownFrame.at.due;
            s.planned = shownFrame.at.due - shownFrame.at.before;
            s.fresh = take >= 0 || s.past <= s.planned;
            seen.push_back(s);
        }
        Game((double)slot + 1);
    }
    void Slots(int n) {
        for (int i = 0; i < n; ++i) Slot();
    }
    Frame shownFrame;

    struct Sum {
        int asIs = 0, moved = 0, stale = 0, late = 0, frames = 0;
    };
    Sum Last(int n) const {
        Sum s;
        int64_t last = -1;
        for (size_t i = seen.size() - std::min<size_t>(n, seen.size()); i < seen.size(); ++i) {
            const Seen& x = seen[i];
            ++(!x.past ? s.asIs : x.past <= x.planned ? s.moved : s.stale);
            if (x.frame != last) ++s.frames, s.late += x.past > 0;
            last = x.frame;
        }
        return s;
    }
};

PaceRun GameOf(int every, double cpu, double gpu) {
    PaceRun r;
    r.every = every;
    r.cpu = [cpu](int) { return cpu; };
    r.gpu = [gpu](int) { return gpu; };
    return r;
}

void RunPace() {
    printf(" the timing on a virtual clock\n");
    struct Case {
        double cpu, gpu;
        int lead;  // at most
    };
    for (const Case c : {Case{0.3, 0.3, 1}, {0.6, 0.5, 2}, {0.7, 1.05, 2}, {0.6, 1.3, 2}, {0.7, 1.5, 2}, {0.8, 1.9, 3},
                         {1.6, 0.8, 3}, {1.8, 1.8, 3}}) {
        PaceRun r = GameOf(2, c.cpu, c.gpu);
        r.Slots(1200);
        const PaceRun::Sum s = r.Last(400);
        char what[160];
        snprintf(what, sizeof(what), "2x, %.1f refreshes of CPU and %.2f of GPU: every second refresh the game's frame, the "
                 "others moved on (%d + %d of 400, shown %d refreshes after its start)", c.cpu, c.gpu, s.asIs, s.moved,
                 r.pace.Lead());
        Check(s.asIs == 200 && s.moved == 200 && s.frames <= 201 && r.pace.Lead() <= c.lead, what);
    }
    {
        // A game too slow for half the refresh: every refresh still shows something new, at the right time.
        PaceRun r = GameOf(2, 0.8, 2.3);
        r.Slots(1200);
        const PaceRun::Sum s = r.Last(400);
        Check(s.stale == 0 && s.frames >= 165 && s.frames <= 180,
              "2x, 2.3 refreshes of GPU: " + std::to_string(s.frames) + " frames of the game in 400 refreshes, " +
                  std::to_string(s.stale) + " repeated");
    }
    for (const Case c : {Case{0.4, 0.5, 1}, {0.6, 0.8, 2}, {0.9, 0.9, 2}}) {
        PaceRun r = GameOf(1, c.cpu, c.gpu);
        r.Slots(1200);
        const PaceRun::Sum s = r.Last(400);
        char what[128];
        snprintf(what, sizeof(what), "the full rate, %.1f and %.1f: a frame of the game in every refresh, %d after its start",
                 c.cpu, c.gpu, r.pace.Lead());
        Check(s.asIs == 400 && s.frames == 400 && r.pace.Lead() <= c.lead, what);
    }
    {
        // Right at the edge of a slot, with noise: the order must not flicker between the two.
        PaceRun r = GameOf(2, 0.6, 1.1);
        uint32_t seed = 7;
        r.gpu = [seed](int) mutable {
            seed = seed * 1664525 + 1013904223;
            return 1.0 + (double)(seed >> 16) / 65536 * 0.3;
        };
        r.Slots(1200);
        const PaceRun::Sum s = r.Last(400);
        Check(s.asIs == 200 && s.moved == 200, "frames done around a slot's start: the same order all the time (" +
                                                   std::to_string(s.asIs) + " + " + std::to_string(s.moved) + ")");
    }
    {
        // A slow frame now and then: moved on to its own time, the pace kept after it.
        PaceRun r = GameOf(2, 0.6, 1.0);
        r.gpu = [](int n) { return n % 50 == 49 ? 2.6 : 1.0; };
        r.Slots(1200);
        const PaceRun::Sum s = r.Last(400);
        Check(s.stale == 0 && s.frames >= 192 && s.asIs >= 185 && r.pace.Lead() == 2,
              "a slow frame every 50: covered by frames moved on, " + std::to_string(s.frames) + " frames of the game in 400");
    }
    {
        PaceRun r = GameOf(2, 0.3, 0.3);
        r.Slots(400);
        const int light = r.pace.Lead();
        r.gpu = [](int) { return 1.5; };
        r.Slots(40);
        const int heavy = r.pace.Lead();
        r.Slots(200);
        r.gpu = [](int) { return 0.3; };
        r.Slots(330);
        const int held = r.pace.Lead();
        r.Slots(600);
        Check(light == 1 && heavy == 2 && held == 2 && r.pace.Lead() == 1,
              "a game that gets heavier is given a refresh more within half a second, and loses it later the second time");
    }
    {
        PaceRun r = GameOf(1, 0.3, 0.3);
        r.Slots(100);
        r.every = 2;
        r.Slots(100);
        const PaceRun::Sum two = r.Last(60);
        r.every = 1;
        r.Slots(100);
        const PaceRun::Sum one = r.Last(60);
        Check(two.asIs == 30 && two.moved == 30 && one.asIs == 60, "2x turned on and off: both at their pace again");
    }
    {
        Pace p;
        p.Tick(100 * kPeriod, kPeriod);
        p.Tick(101 * kPeriod, kPeriod);
        const int64_t at = p.Now().index;
        p.Tick(103 * kPeriod, 2 * kPeriod);
        Check(p.Now().index == at + 2 && p.Now().spanned == 2 && p.Period() == kPeriod,
              "a runtime that reports twice the refresh for a late frame: the refresh stays, two slots pass");
        Pace other;
        other.Tick(100 * kPeriod, 11'111'111);
        other.Tick(101 * kPeriod, kPeriod);
        Check(other.Period() == kPeriod, "... a headset set to a lower refresh: that one counts");
        const Pace::Frame a = p.Start(2);
        for (int i = 0; i < 2; ++i) p.Tick((104 + i) * kPeriod, kPeriod);
        const Pace::Frame b = p.Start(2);
        Check(a.due == a.slot + 2 && a.time == (103 + 2) * kPeriod && b.due == a.due + 2 && b.before == a.due &&
                  b.time == a.time + 2 * kPeriod,
              "a frame's display time is its slot's");
    }
    Check(MoveOn(0, 2, kPeriod, 2 * kPeriod) == 0 && std::fabs(MoveOn(1, 2, kPeriod, 2 * kPeriod) - 0.5f) < 1e-3f &&
              std::fabs(MoveOn(1, 3, kPeriod, 3 * kPeriod) - 1 / 3.0f) < 1e-3f && MoveOn(2, 2, kPeriod, 2 * kPeriod) == 1 &&
              MoveOn(5, 2, kPeriod, 2 * kPeriod) == 1 && std::fabs(MoveOn(1, 2, kPeriod, 0) - 0.5f) < 1e-3f &&
              std::fabs(MoveOn(1, 2, kPeriod, 10 * kPeriod) - 0.35f) < 1e-3f,
          "how far a frame is moved on: its share of the game's step, never past it");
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
    c.wanted = c.started = true;
    Check(Decide(c) == Block::None, "on when asked for and nothing is in the way");
    auto with = [&](bool Guards::*field, bool value) {
        Guards d = c;
        d.*field = value;
        return Decide(d);
    };
    Check(with(&Guards::vectorXr, true) == Block::VectorXr, "off with VectorXR's layer");
    Check(with(&Guards::simQvfr, true) == Block::SimQvfr, "off with Sim-QVFR running in the game");
    wchar_t before[MAX_PATH] = {};
    const bool had = GetEnvironmentVariableW(L"SIM_QVFR_INI", before, MAX_PATH) > 0;
    SetEnvironmentVariableW(L"SIM_QVFR_INI", nullptr);
    const bool unset = qvfr::framegen::SimQvfrStarted();
    SetEnvironmentVariableW(L"SIM_QVFR_INI", L"");
    const bool empty = qvfr::framegen::SimQvfrStarted();
    SetEnvironmentVariableW(L"SIM_QVFR_INI", L"C:\\sim-qvfr\\sim-qvfr.ini");
    const bool set = qvfr::framegen::SimQvfrStarted();
    SetEnvironmentVariableW(L"SIM_QVFR_INI", had ? before : nullptr);
    Check(!unset && !empty && set, "Sim-QVFR counts as running only with its launch settings, not by its DLL alone");
    Check(with(&Guards::stopped, true) == Block::Stopped, "off after a fault in the mod's diagnostics");
    Check(with(&Guards::failed, true) == Block::Failed, "off after the runtime kept a frame call");
    Check(with(&Guards::own, false) == Block::Restart, "off in a session that started without it");
    Check(with(&Guards::sharing, false) == Block::NoSharing, "off without shared textures");
    Check(with(&Guards::started, false) == Block::Starting, "waits for the session's first frame");
    c.warps = true;
    Check(Decide(c) == Block::None && with(&Guards::quadViews, false) == Block::NoQuadViews &&
              with(&Guards::image, false) == Block::NoImage && with(&Guards::vectors, false) == Block::NoVectors &&
              with(&Guards::fullRate, true) == Block::FullRate && with(&Guards::broken, true) == Block::Broken,
          "with generated frames: quad views, the track's image, its vectors, a game under the refresh, no fault");
    c.warps = false;
    const char* const line = "Frame generation: off: the mod's OpenXR layer is not loaded";
    qvfr::framegen::OnFrame(true, false, false);
    const bool silent = InLog(line) == 0;
    qvfr::EditCfg([](qvfr::Config& k) { k.framegenMode = qvfr::FramegenMode::Repeat; });
    for (int i = 0; i < 3; ++i) qvfr::framegen::OnFrame(false, false, false);
    const bool openVr = InLog(line) == 0;
    for (int i = 0; i < 3; ++i) qvfr::framegen::OnFrame(true, false, false);
    Check(silent && openVr && InLog(line) == 1,
          "path=openxr without the layer: one line with the reason, none while off; path=openvr: none");
    qvfr::EditCfg([](qvfr::Config& k) { k.framegenMode = qvfr::FramegenMode::Off; });
}

}  // namespace

int RunFramegen() {
    printf("Frame generation\n");
    RunGuards();
    RunPace();
    RunAuto();
    g_failures += RunFramegenPicture();  // last: it ends with frame generation off for good
    printf("%s (%d failures)\n", g_failures ? "Frame generation test FAILED" : "Frame generation test OK", g_failures);
    return g_failures ? 1 : 0;
}
