// The game's D3D11 device and GPU timestamps per frame phase (M4.5).
// The device comes from the Submit textures and is checked at every Submit; the proxy holds one reference to the
// immediate context, so a cached pointer can never point at a destroyed or a new device. Every D3D11 object of the
// proxy (composition, copies, shots, queries) must be dropped when Generation() changes.
// Timestamps: one disjoint query and a timestamp per mark per frame, read without flushing a few frames later on the
// render thread. A span is GPU time between two points in the game's command stream, so it also holds GPU idle time
// when the game is CPU bound. Does not depend on SteamVR: works on any OpenVR runtime (OpenComposite included).
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <vector>

namespace qvfr::gpu {

// The game's immediate context (no extra reference for the caller) or null before the first D3D11 Submit.
ID3D11DeviceContext* Context();
uint32_t Generation();  // 0 before the first device; +1 at every device change
// Every Submit with a D3D11 texture (before the proxy draws for it). Returns true when the device changed.
bool OnSubmitTexture(void* d3dTexture);
// The same for an entry that gets the game's ID3D11Device itself (no reference taken over from the caller).
bool OnDevice(void* d3d11Device);

enum Phase { OuterL, OuterR, FocusL, FocusR, ComposeL, ComposeR, kPhases };
const char* PhaseName(int p);  // CSV column part: outer_l, ..., compose_r

// Render thread only (other threads are ignored). FrameStart at the WaitGetPoses exit of frame `no`; FrameEnd right
// before the last Submit of the frame. A mark that was already set in the frame keeps its first value.
void FrameStart(uint64_t no);
void FrameEnd();
void Begin(Phase p);
void End(Phase p);

// Spans inside the eye groups, for the cost of the MVR steps: the engine's render tasks of each group (CPhase1Render
// with the proxy's work around it, CSSAORender through CPhase2Render, CPhase3Render) and the proxy's parts of the MVR
// G-buffer (mvr_pass). Same rules as the phases: render thread only, the first Begin and End of a frame count.
enum Span {
    P1OuterL, P1OuterR, P1FocusL, P1FocusR,      // CPhase1Render (outer: with the MVR part; focus: skipped or own)
    LitOuterL, LitOuterR, LitFocusL, LitFocusR,  // CSSAORender start -> CPhase2Render end
    P3OuterL, P3OuterR, P3FocusL, P3FocusR,      // CPhase3Render
    EarlyL, EarlyR,                              // focus's SSAO and lights run early in outer's group (B9a)
    CopyBackL, CopyBackR,                        // slice 0 of the copies into the game's targets
    ExtractL, ExtractR,                          // slice 1's corners into the stash (colors and the depth pass)
    MaskStashL, MaskStashR,                      // the masks into the stash
    FillL, FillR,                                // the stash into focus's clones and the masks in the window
    FwdOutL, FwdOutR,                            // B9d: the live forward pass's corners into focus's clones
    // DLSS at each view's TAA resolve (dlaa.cpp), each kind in the order outer L, outer R, focus L, focus R:
    DlssOuterL, DlssOuterR, DlssFocusL, DlssFocusR,                  // the whole step, inputs to the copy into the target
    DlssEvalOuterL, DlssEvalOuterR, DlssEvalFocusL, DlssEvalFocusR,  // NVIDIA's evaluation
    DlssMvOuterL, DlssMvOuterR, DlssMvFocusL, DlssMvFocusR,          // mvr_motion: outer's stored, focus's made
    DlssDispOuterL, DlssDispOuterR, DlssDispFocusL, DlssDispFocusR,  // the displays pass
    CarryOuterL, CarryOuterR, CarryFocusL, CarryFocusR,              // DLSS SR: the textures carried to the view's size
    FgInputsOuterL, FgInputsOuterR, FgInputsFocusL, FgInputsFocusR,  // frame generation inputs (framegen_inputs.h)
    // O3, outer's CForwardRender (mvr_pass): the targets into the copies at its first bind, the MVR draws, slice 0 back
    // into the game's targets, slice 1 into focus's clones.
    O3InL, O3InR, O3MvrL, O3MvrR, O3BackL, O3BackR, O3OutL, O3OutR,
    LtOuterL, LtOuterR, LtFocusL, LtFocusR,  // CLiveTrackRender (outer: with the MVR part; skipped: what replaces it)
    EarlyMapL, EarlyMapR,                    // focus's live track map run early in outer's group
    kSpans
};
const char* SpanName(int s);  // "p1 outer L", ...
void SpanBegin(Span s);
void SpanEnd(Span s);

// GPU time of every engine task of the frame ([debug] gpu_tasks, live), for the passes no span covers: shadows, the
// reflection map, the mirrors. Render thread only. A task that runs inside another one counts in both.
struct TaskTime {
    int id = -1;         // TaskName
    float startMs = 0;   // from FrameStart
    float ms = 0;
};
void SetTasks(bool on);
bool TasksOn();
int TaskId(const char* name);  // the same name gets the same id for the whole session; -1: no room
const char* TaskName(int id);
int TaskBegin(int id);  // the entry for TaskEnd, -1 when the task is not measured
void TaskEnd(int entry);
// A step of the mod's own among the tasks, while one is alive ("mod ..." in tasks.csv).
class StepTimer {
public:
    explicit StepTimer(const char* name) : entry_(TasksOn() ? TaskBegin(TaskId(name)) : -1) {}
    ~StepTimer() { TaskEnd(entry_); }
    StepTimer(const StepTimer&) = delete;
    StepTimer& operator=(const StepTimer&) = delete;

private:
    int entry_;
};

// What the graphics card did in both outer eyes' live track, G-buffer and forward passes ([debug] gpu_stats, live):
// tells geometry from pixels. With Multi-View Rendering the driver decides what counts per view.
constexpr Span kStatSpans[] = {P1OuterL, P1OuterR, P3OuterL, P3OuterR, LtOuterL, LtOuterR};
constexpr int kStats = sizeof(kStatSpans) / sizeof(kStatSpans[0]);
struct PassStats {
    bool ok = false;  // measured in that frame
    uint64_t vsRuns = 0, clipped = 0, drawn = 0, psRuns = 0;  // clipped, drawn: primitives into and out of the clipper
    uint64_t samples = 0;                                     // that passed the depth and stencil test
};
void SetStats(bool on);
bool StatsOn();

struct Result {
    uint64_t frame = 0;
    float frameMs = -1;          // FrameStart -> FrameEnd, < 0 when not measured
    float phaseMs[kPhases] = {};  // < 0 when the phase did not run in that frame
    float spanMs[kSpans] = {};    // < 0 when the span did not run in that frame
    std::vector<TaskTime> tasks;  // in the order they began; empty with gpu_tasks off
    PassStats stats[kStats];
};
// Frames measured since the last call, oldest first; returns how many were written to out (at most max).
int Take(Result* out, int max);
bool Enabled();  // [timing] gpu=1 and a device

void Release();  // VR_Shutdown: queries and the context reference

}  // namespace qvfr::gpu
