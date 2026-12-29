// The gaze lookup on its own thread (gaze_thread.h) over a made-up runtime that takes a set time per lookup and answers
// with the frame it was asked for, so a result of another frame, or a lookup after the session went, shows.

#include "gaze_thread.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "common.h"
#include "xr_smoke.h"

namespace {

using qvfr::GazeThread;
using qvfr::LatePlaces;
using qvfr::NowMs;

int g_failures = 0;

void Check(bool ok, const char* what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

std::atomic<bool> g_session{true}, g_active{true};
std::atomic<int> g_afterSession{0}, g_running{0};
std::atomic<double> g_lookupMs{0.1};
std::atomic<bool> g_held{false};  // the runtime answers only once this is over

void Spin(double ms) {
    for (const double end = NowMs() + ms; NowMs() < end;) YieldProcessor();
}

void Entered() {
    if (!g_session) ++g_afterSession;
}

XrResult XRAPI_CALL State(XrSession, const XrActionStateGetInfo*, XrActionStatePose* st) {
    Entered();
    st->isActive = g_active ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
}

// The gaze `time` hundredths of a degree right.
XrResult XRAPI_CALL Locate(XrSpace, XrSpace, XrTime time, XrSpaceLocation* loc) {
    ++g_running;
    Entered();
    Spin(g_lookupMs);
    while (g_held) YieldProcessor();
    Entered();
    const double half = -(double)(time % 3000) / 100 / 57.29577951308232 / 2;
    loc->pose.orientation = {0, (float)std::sin(half), 0, (float)std::cos(half)};
    loc->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    --g_running;
    return XR_SUCCESS;
}

GazeThread::Job JobOf(uint64_t frame) {
    GazeThread::Job j;
    j.frame = frame;
    j.time = (XrTime)frame;
    j.state = State;
    j.locate = Locate;
    return j;
}

bool RightGaze(const GazeThread::Result& r, uint64_t frame) {
    const double degrees = std::atan2(r.look.dir[0], -r.look.dir[2]) * 57.29577951308232;
    return r.frame == frame && r.look.ok && std::fabs(degrees - (double)(frame % 3000) / 100) < 0.01;
}

}  // namespace

int RunGazeThread() {
    printf("The gaze lookup on a thread of its own (gaze_thread.h)\n");
    {
        GazeThread t;
        GazeThread::Result r;
        Check(!t.Take(1, r), "nothing to take before the first lookup");
        int ready = 0, wrong = 0, twice = 0;
        std::vector<double> start, take;
        uint64_t frame = 0;
        for (int i = 0; i < 2000; ++i) {
            const double a = NowMs();
            t.Start(JobOf(++frame));
            const double b = NowMs();
            Spin(0.5);
            const double c = NowMs();
            const bool got = t.Take(frame, r);
            const double d = NowMs();
            start.push_back(b - a);
            take.push_back(d - c);
            ready += got;
            wrong += got && !RightGaze(r, frame);
            twice += t.Take(frame, r);
        }
        std::sort(start.begin(), start.end());
        std::sort(take.begin(), take.end());
        printf("  0.1 ms lookups, 0.5 ms until they are needed: %d of 2000 ready; on the render thread p50 %.4f + %.4f ms, "
               "p99 %.4f + %.4f ms\n",
               ready, start[1000], take[1000], start[1980], take[1980]);
        Check(ready >= 1000, "most lookups are ready in time, also on a busy PC");
        Check(wrong == 0 && twice == 0, "each result is its own frame's and comes once");
        Check(start[1000] + take[1000] < 0.02, "the render thread spends far less than the lookup takes");

        int early = 0, missing = 0;
        std::vector<double> late;
        for (int i = 0; i < 100; ++i) {
            g_held = true;
            t.Start(JobOf(++frame));
            Spin(0.3);
            const double c = NowMs();
            early += t.Take(frame, r);
            late.push_back(NowMs() - c);
            g_held = false;
            bool there = false;
            for (int k = 0; k < 1000 && !(there = t.Take(frame, r)); ++k) Sleep(1);
            missing += !there;
            wrong += there && !RightGaze(r, frame);
        }
        std::sort(late.begin(), late.end());
        printf("  a runtime that does not answer: asking for the result takes p50 %.4f ms\n", late[50]);
        Check(early == 0 && late[50] < 0.02, "a lookup that is not done is not waited for");
        Check(missing == 0 && wrong == 0, "... and its result is there later");

        // The session goes while a lookup may run.
        g_lookupMs = 0.3;
        int left = 0, running = 0;
        for (int i = 0; i < 300; ++i) {
            t.Start(JobOf(++frame));
            Spin(0.01 * (i % 40));
            t.Quiet();
            running += g_running;
            g_session = false;
            Spin(0.05);
            left += t.Take(frame, r);
            g_session = true;
        }
        Check(running == 0 && left == 0 && g_afterSession == 0, "after Quiet no lookup runs, comes or is left");

        t.Start(JobOf(++frame));
        t.Stop();
        g_session = false;
        Sleep(5);
        g_session = true;
        Check(g_afterSession == 0 && !t.Take(frame, r), "Stop ends the thread");
        g_lookupMs = 0.1;
        t.Start(JobOf(++frame));
        for (int i = 0; i < 200 && !t.Take(frame, r); ++i) Sleep(1);
        Check(RightGaze(r, frame), "... and the next lookup starts a new one");
        g_active = false;
        t.Start(JobOf(++frame));
        for (int i = 0; i < 200 && !t.Take(frame, r); ++i) Sleep(1);
        Check(r.frame == frame && !r.look.active && !r.look.ok, "an inactive action gives no gaze");
        t.Stop();
        t.Stop();
    }
    {
        LatePlaces p;
        Check(!p.Plan(true) && !p.Eyes() && !p.Groups(), "the first frame looks the gaze up itself");
        Check(p.Plan(true) && p.Eyes() && !p.Eyes() && p.Groups() && !p.Groups(),
              "the next one hands it over and picks it up, once each");
        const bool handed = p.Plan(true) && p.Eyes();
        Check(handed && !p.Plan(true) && !p.Eyes(), "no eye groups in the frame before (a menu): itself again");
        p.Groups();
        const bool planned = p.Plan(true), early = p.Groups(), started = p.Eyes();
        Check(planned && !early && started, "groups before the eyes were asked: nothing to pick up");
        Check(!p.Plan(true), "... and the next frame does it itself");
        p.Eyes();
        p.Groups();
        Check(!p.Plan(false) && !p.Eyes() && !p.Groups() && p.Plan(true), "a frame that syncs keeps the lookup");
    }
    printf("%s (%d failures)\n", g_failures ? "Gaze thread test FAILED" : "Gaze thread test OK", g_failures);
    return g_failures ? 1 : 0;
}
