// Frame CPU profile ([debug] frame_profile): where the render thread spends the game's frame outside the four eye
// groups. Every interval between two marks on the render thread goes to exactly one bucket: the eye group while one
// runs, otherwise the innermost of the engine task being executed, an OpenVR call into the runtime or a part of the
// proxy's own work, under the frame phase it happened in. Off by default: then every mark is one relaxed load.
//
// Phases of a frame: WGP (WaitGetPoses entry to the runtime's return), before the groups (to outer L's CBeginEye),
// between the groups, after them (to Submit L), Submit L, between the Submits, Submit R, after Submit R (to the next
// WaitGetPoses). The game's CPU as the proxy logs it (WGP->Submit) is the runtime's WaitGetPoses return to the end of
// the runtime's Submit R.
#pragma once

#include <atomic>
#include <cstdint>

namespace qvfr::frameprof {

enum class Part : uint8_t {
    WgpBefore,       // WaitGetPoses before the runtime's call: frame stats, DLAA, quad and SR frame starts
    WgpAfter,        // WaitGetPoses after the runtime's call: frame stats, gaze, hotkeys, log, the focus window
    SubmitPre,       // Submit before the composition: texture checks, quad's and SR's Submit hooks
    SubmitCompose,   // quad::PrepareSubmit (the 4->2 composition)
    SubmitGpuEnd,    // gpu::FrameEnd (the frame's GPU timestamps)
    SubmitOverlays,  // settings panel, performance overlay and test toast
    SubmitPost,      // Submit after the runtime's call: frame bookkeeping
    kCount
};

extern std::atomic<bool> g_live;  // the profile counts (switched on and started at a WaitGetPoses)
inline bool Live() { return g_live.load(std::memory_order_relaxed); }

// [debug] frame_profile (live, any thread): takes effect at the next WaitGetPoses.
void SetOn(bool on);
bool GetOn();

// Engine task names (quad: the task's class name), asked once per vtable.
using TaskNamer = bool (*)(void* task, char* out, size_t n);
void SetTaskNamer(TaskNamer namer);
// OpenVR method names, asked once per method.
using VrNamer = const char* (*)(int iface, int method);
void SetVrNamer(VrNamer namer);

// Render thread marks.
void WgpEnter();     // the game called WaitGetPoses (the profile starts or stops here)
void WgpReturned();  // the runtime's WaitGetPoses returned: the game's CPU starts
void GroupBegin(int group);  // 0..3: outer L, outer R, focus L, focus R (quad's CBeginEye detour)
void GroupEnd(int group);    // quad's CEndEye detour, after its work
void SubmitEnter(int eye);
void SubmitLeave(int eye);

// Scopes on the render thread (others are ignored). A scope opened while the profile did not count stays inactive.
class Scope {
public:
    Scope() = default;
    ~Scope() {
        if (depth_) Pop(depth_, epoch_);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

protected:
    static void Pop(int depth, uint32_t epoch);
    int depth_ = 0;  // stack depth after the push; 0 = inactive
    uint32_t epoch_ = 0;
};

class TaskScope : public Scope {
public:
    explicit TaskScope(void* task) {
        if (Live()) Push(task);
    }

private:
    void Push(void* task);
};

class VrScope : public Scope {
public:
    VrScope(int iface, int method) {
        if (Live()) Push(iface, method);
    }

private:
    void Push(int iface, int method);
};

class PartScope : public Scope {
public:
    explicit PartScope(Part part) {
        if (Live()) Push(part);
    }

private:
    void Push(Part part);
};

// Render thread, from the stats: lines for the window since the previous call, counters reset.
void LogStats();

// qvfr_proxy_smoke: frames counted since the profile started, the scope depth now (0 when every scope closed).
uint64_t TestFrames();
int TestDepth();

}  // namespace qvfr::frameprof
