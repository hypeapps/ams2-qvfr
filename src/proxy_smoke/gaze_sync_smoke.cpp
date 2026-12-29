// The rules for the layer's xrSyncActions (gaze_sync.h) on a made-up player and runtime, on a clock of their own.
//
// The player: the eyes hold a point for 0.25 to 0.8 s and jump to the next one within 40 ms; the head turns now and
// then, and the eyes then turn against it to stay on their point. The runtimes: a fresh gaze at every lookup, or the one
// of the last sync, kept relative to the head or in the room.

#include "gaze_sync.h"

#include <cmath>
#include <cstdio>
#include <random>

#include "xr_smoke.h"

namespace {

using qvfr::GazeLook;
using qvfr::GazeSync;

int g_failures = 0;

void Check(bool ok, const char* what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

enum class Runtime { Fresh, LatchedToHead, LatchedInRoom };

struct Player {
    std::mt19937 random{7};
    bool still = false;
    double head = 0, headSpeed = 0, headUntil = 0;  // degrees, per ms
    double from = 0, to = 0, jumpAt = 0, nextAt = 500;  // the point looked at, in the room

    double Range(double a, double b) { return std::uniform_real_distribution<double>(a, b)(random); }
    void Step(double now, double ms) {
        if (still) return;
        if (now >= headUntil) {
            headSpeed = Range(0, 1) < 0.3 ? Range(-0.12, 0.12) : 0;
            headUntil = now + Range(300, 900);
        }
        head += headSpeed * ms;
        if (now >= nextAt) {
            from = Point(now);
            to = head + Range(-20, 20);
            jumpAt = now;
            nextAt = now + Range(250, 800);
        }
    }
    double Point(double now) const { return from + (to - from) * std::fmin((now - jumpAt) / 40, 1); }
    double Eye(double now) const { return Point(now) - head; }
};

GazeLook Toward(double degrees) {
    GazeLook l;
    l.active = l.ok = true;
    l.dir[0] = std::sin(degrees / 57.29577951308232);
    l.dir[2] = -std::cos(degrees / 57.29577951308232);
    return l;
}

struct Result {
    int frames = 0, syncs = 0, longestGap = 0;
    double decidedAt = -1, backAt = -1;
    GazeSync::Change last = GazeSync::Change::None;
};

// `seconds` of frames of `frameMs`. `raceShare`: how often the tracker has a new sample between the two lookups.
Result Play(GazeSync& g, Player& p, Runtime runtime, double& now, double seconds, double frameMs = 11.1,
            double raceShare = 0.04) {
    static double latchedEye = 0, latchedPoint = 0;
    Result r;
    int gap = 0;
    for (const double end = now + seconds * 1000; now < end; now += frameMs) {
        p.Step(now, frameMs);
        ++r.frames;
        const double eye = p.Eye(now);
        if (!g.Due(now)) {
            g.Skipped(true);
            r.longestGap = (std::max)(r.longestGap, ++gap);
            continue;
        }
        const bool race = p.Range(0, 1) < raceShare;
        const GazeLook before = Toward(runtime == Runtime::Fresh ? (race ? p.Eye(now - 8) : eye)
                                       : runtime == Runtime::LatchedToHead ? latchedEye
                                                                           : latchedPoint - p.head);
        latchedEye = eye;
        latchedPoint = p.Point(now);
        ++r.syncs;
        gap = 0;
        const bool compare = g.Compares();
        const GazeSync::Change c = g.Synced(now, true, compare ? &before : nullptr, Toward(eye));
        if (c == GazeSync::Change::None) continue;
        r.last = c;
        (c == GazeSync::Change::Back ? r.backAt : r.decidedAt) = now;
    }
    return r;
}

}  // namespace

int RunGazeSync() {
    printf("When the layer syncs for the gaze (gaze_sync.h)\n");
    using Mode = GazeSync::Mode;
    using Change = GazeSync::Change;
    for (const double frameMs : {8.3, 11.1, 13.9}) {
        printf(" frames of %.1f ms\n", frameMs);
        {
            GazeSync g;
            Player p;
            double now = 1000;
            const Result a = Play(g, p, Runtime::Fresh, now, 60, frameMs);
            printf("  fresh gaze: decided after %.1f s with %d movements, %d jumps\n", (a.decidedAt - 1000) / 1000,
                   g.Movements(), g.Jumps());
            Check(a.last == Change::OnDemand && a.decidedAt < 31000, "a fresh gaze is found within 30 s");
            const Result b = Play(g, p, Runtime::Fresh, now, 600, frameMs);
            Check(b.last == Change::None && b.syncs >= 580 && b.syncs <= 601, "... then one sync a second, for ten minutes");

            const double switched = now;
            const Result c = Play(g, p, Runtime::LatchedToHead, now, 60, frameMs);
            printf("  the gaze latched from then on: noticed after %.1f s\n", (c.backAt - switched) / 1000);
            Check(c.last == Change::Back && c.backAt - switched < 8000 && g.GetMode() == Mode::EveryFrame,
                  "a gaze that needs the sync after all brings every frame back within seconds");
            const Result d = Play(g, p, Runtime::Fresh, now, 60, frameMs);
            Check(d.syncs == d.frames, "... and it stays so");
        }
        for (const Runtime runtime : {Runtime::LatchedToHead, Runtime::LatchedInRoom}) {
            const char* name = runtime == Runtime::LatchedToHead ? "latched relative to the head" : "latched in the room";
            int wrong = 0, everyFrame = 0;
            for (unsigned seed = 1; seed <= 200; ++seed) {
                GazeSync g;
                Player p;
                p.random.seed(seed);
                double now = 1000;
                const Result r = Play(g, p, runtime, now, 90, frameMs);
                wrong += g.GetMode() == Mode::OnDemand || r.last == Change::OnDemand || r.last == Change::Back;
                everyFrame += r.syncs == r.frames;
            }
            printf("  gaze %s: taken for a fresh one in %d of 200 runs\n", name, wrong);
            Check(wrong == 0 && everyFrame == 200, "a latched gaze keeps one sync in every frame");
        }
    }
    {
        GazeSync g;
        Player p;
        p.still = true;
        double now = 1000;
        const Result r = Play(g, p, Runtime::Fresh, now, 240);
        Check(r.last == Change::Unclear && r.syncs == r.frames && !g.Compares(),
              "eyes that never move: every frame, and the comparisons end");
    }
    {
        GazeSync g;
        Player p;
        double now = 1000;
        Play(g, p, Runtime::Fresh, now, 60);
        g.Synced(now, true, nullptr, Toward(0));
        g.Skipped(true);
        Check(!g.Due(now + 500) && g.Due(now + 1000), "on demand: due after a second");
        g.Skipped(false);
        Check(!g.Due(now + 50) && g.Due(now + 100), "... after 100 ms while the action is inactive");
        g.Synced(now, false, nullptr, GazeLook{});
        g.Changed();
        Check(g.Due(now + 1) && !g.Compares(), "... and at once after a change of the session's state, without a comparison");
        g.Synced(now + 1, true, nullptr, Toward(3));
        const GazeLook before;
        GazeSync::Change c = GazeSync::Change::None;
        for (int i = 1; i <= 2; ++i) c = g.Synced(now + 1 + 1000 * i, true, &before, Toward(3 + 10.0 * i));
        Check(c == Change::Back, "an action that goes inactive without a sync brings every frame back");
    }
    printf("%s (%d failures)\n", g_failures ? "Gaze sync test FAILED" : "Gaze sync test OK", g_failures);
    return g_failures ? 1 : 0;
}
