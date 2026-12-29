// --mirror-rate: which frames draw the car's mirrors (mirror_rate.h), without SteamVR, a GPU and the proxy DLL.
#include <cstdio>
#include <string>

#include "mirror_rate.h"

namespace {

using namespace qvfr::mirrors;

int g_bad = 0;
void Check(bool ok, const std::string& what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_bad;
}

// The three tasks of a frame: 'M' drawn, '.' skipped, '?' some of them only.
char Frame(Rate& r, uint64_t frame) {
    int skipped = 0;
    for (const Task t : {Task::Gather, Task::Record, Task::Play}) skipped += r.Skip(t, frame);
    return skipped == 0 ? 'M' : skipped == 3 ? '.' : '?';
}
std::string Run(Rate& r, uint64_t& frame, int n) {
    std::string s;
    for (int i = 0; i < n; ++i) s += Frame(r, ++frame);
    return s;
}

}  // namespace

int RunMirrorRate() {
    printf("The car's mirrors in every n-th frame\n");
    uint64_t frame = 100;
    {
        Rate r;
        Check(!r.On() && Run(r, frame, 5) == "MMMMM", "every frame without the setting");
    }
    for (const auto& [every, want] : {std::pair{2, "M.M.M.M."}, std::pair{3, "M..M..M."}, std::pair{4, "M...M..."}}) {
        Rate r;
        r.Set(every);
        const std::string got = Run(r, frame, 8);
        Check(got == want, "every " + std::to_string(every) + ": " + got + ", the first frame drawn");
        Check(r.kept + r.skipped == 8 && r.kept == (uint64_t)((8 + every - 1) / every), "  counted");
    }
    {
        Rate r;
        r.Set(9);
        Check(r.Every() == kMaxEvery, "a larger number is the largest");
        r.Set(0);
        Check(r.Every() == 1, "a smaller one every frame");
    }
    {  // a change between the tasks of a frame: the frame stays whole
        Rate r;
        r.Set(2);
        Frame(r, ++frame);
        ++frame;
        const bool gather = r.Skip(Task::Gather, frame);
        r.Set(1);
        Check(gather && r.Skip(Task::Record, frame) && r.Skip(Task::Play, frame), "switched off inside a skipped frame: all three skipped");
        Check(Run(r, frame, 3) == "MMM", "then every frame");
        ++frame;
        const bool drawn = !r.Skip(Task::Gather, frame);
        r.Set(2);
        Check(drawn && !r.Skip(Task::Record, frame) && !r.Skip(Task::Play, frame), "switched on inside a drawn frame: all three drawn");
    }
    {  // frames without the mirrors' tasks (a menu), and tasks without their first one
        Rate r;
        r.Set(2);
        Frame(r, ++frame);
        Frame(r, ++frame);  // skipped
        Check(!r.Skip(Task::Record, frame + 5) && !r.Skip(Task::Play, frame + 5), "a frame that starts with a later task is drawn");
        Check(!r.Skip(Task::None, frame), "another task never skipped");
    }
    {  // the first frame after a menu, and after a new frame graph, draws them
        Rate r;
        r.Set(4);
        Check(Run(r, frame, 2) == "M.", "drawn, then skipped");
        frame += 100;
        Check(Run(r, frame, 5) == "M...M", "drawn first after 100 frames without the tasks");
        r.Restart();
        Check(Run(r, frame, 5) == "M...M", "drawn first after a new frame graph");
        ++frame;
        Check(Run(r, frame, 3) == "...", "one frame number left out changes nothing");
    }
    {  // the log's counters: only frames with the setting on
        Rate r;
        Run(r, frame, 50);
        Check(r.kept == 0 && r.skipped == 0, "nothing counted with every frame drawn");
        r.Set(2);
        Run(r, frame, 10);
        Check(r.kept == 5 && r.skipped == 5, "then 5 and 5 of 10");
    }
    Check(TaskOf("CHUDMirrorSceneGather") == Task::Gather && TaskOf("CHUDMirrorRender") == Task::Record &&
              TaskOf("CHUDMirrorRenderFinish") == Task::Play && TaskOf("CPhase1Render") == Task::None && TaskOf("") == Task::None,
          "the engine's tasks by class name");
    printf("%s\n", g_bad ? "FAILED" : "OK");
    return g_bad ? 1 : 0;
}
