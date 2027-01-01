// Quad mode ([quad] mode=quad): two more eye groups in the engine's VR task graph render the focus views.
// The builder loop runs for views 2, 3 and 4 (4-byte patch); views 3 and 4 do not fit the render context arrays,
// so their tasks get view 2, and the focus groups swap the view 2 fields of the context for their own camera data
// while they run. M4.3: the game renders at the focus size with the full projection (outer), and the focus groups get
// the focus window of their eye (projection in the eye camera and in the VR device eye data). M4.4: at Submit the proxy
// composes each eye from outer and focus into a grid-size image (compose.h); shots compare the focus views with their
// window in the outer views and in the composed eyes. M5: the focus window follows the gaze every frame (DFR), with
// the fixed center (FFR) as the fallback.
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <functional>
#include <string>

#include "focus_geometry.h"

namespace qvfr::quad {

// How one eye's image is put together from outer and focus (the entry's composition, compose.h in the proxy).
struct EyeLayout {
    uint32_t gridW = 0, gridH = 0;          // the view's size (the SteamVR size)
    // A view crop: the output is the whole eye, black but for the view, which starts at cutX, cutY. 0 = the grid's size.
    uint32_t fullW = 0, fullH = 0, cutX = 0, cutY = 0;
    uint32_t OutW() const { return fullW ? fullW : gridW; }
    uint32_t OutH() const { return fullH ? fullH : gridH; }
    uint32_t outerW = 0, outerH = 0;        // outer texture (the whole FOV)
    uint32_t focusTexW = 0, focusTexH = 0;  // focus texture (the window's image)
    uint32_t focusW = 0, focusH = 0;        // focus window in grid pixels
    uint32_t x0 = 0, y0 = 0;                // focus window position in the grid
    float marginPx = 0;                     // hidden band at the focus edge (not in mbucchia)
    // Soft edge inside the margin. mbucchia's smoothen_focus_view_edges: a blend band per side as a fraction of the shown
    // focus, the focus weight at least 0.5 up to the edge (0 = hard edge). legacyEdge: the pre-M7 curve instead, from 0
    // to full focus over featherPx grid pixels (0 = hard edge).
    float smoothen = 0;
    bool legacyEdge = false;
    float featherPx = 0;
    // The sharpening of the focus image (0 = none, else 1 + SharpeningFilter) and its strength, 0..1.
    int filter = 0;
    float filterStrength = 0;
    // Debug overlay (M4.5): blend band edges and the gaze point.
    bool overlay = false;
    int gazeMode = 0;                 // 0 = no gaze, 1 = live, 2 = frozen
    float gazeX = 0, gazeY = 0;       // gaze point in grid pixels
};
// The entry's composition: `draw` composes eye 0 (left) or 1 (right) from outer and focus (2D textures of the layout's
// sizes, one sample, the same format) and returns the composed image (owned by the entry, valid until the eye's next
// draw) or null; `release` drops its D3D11 objects (device change, VR_Shutdown). Called under this module's lock on the
// render thread, inside PrepareSubmit.
struct Composer {
    ID3D11Texture2D* (*draw)(ID3D11DeviceContext* ctx, int eye, ID3D11Texture2D* outer, ID3D11Texture2D* focus,
                             const EyeLayout& l) = nullptr;
    void (*release)() = nullptr;
};

// All functions guard themselves (SEH); call them outside Guarded.
// What Install did: `on` the engine hooks and the builder patch are in; else `why` not (the settings, the game build).
struct InstallResult {
    bool on = false;
    std::string why;
};
// VR_Init: engine hooks and the builder patch (only on the supported exe). A composer without `draw`: the entry's
// runtime composes, and the entry takes each frame's views with TakeViews.
InstallResult Install(const Composer& composer);
// The entry's views: the 1:1 grid and both eye frusta, read when the first size query of a VR session places the
// focus window. Empty: none, the game keeps its size.
using ReadViews = std::function<bool(focus::Views&)>;
// The first call of a VR session places the focus window; with the hooks in place the game gets the focus size.
void AdjustSize(const ReadViews& read, uint32_t* w, uint32_t* h);
// The texture sizes of a session as the entry's runtime offers them (AdjustSize derives them from the settings): the
// game's (its eye targets), outer's and focus's.
struct Sizes {
    uint32_t gameW = 0, gameH = 0, outerW = 0, outerH = 0, focusW = 0, focusH = 0;
};
// As AdjustSize, with the sizes given: the first call of a VR session places the focus window. True: quad views run
// with these sizes this session.
bool SetupSizes(const ReadViews& read, const Sizes& sizes);
// The game's D3D11 device is known (gpu.h): a new one drops the objects made with the old one; the first puts the D3D11
// hooks in. OnSubmitBegin does the same at the first Submit.
void OnDevice();
// The entry's session ended: the copies and the composition's objects go (the hooks stay).
void ReleaseDeviceObjects();
// An entry without eye images and its device before the game draws its eyes (Sim-QVFR gives it at a menu): only the
// OMSetRenderTargets hook goes in, to see what the eye groups write; nothing else changes. EyeOutputSeen: outer L wrote a
// target in the game's or outer's size (the track's first frame, the standalone proxy's first Submit); then OnDevice.
void WatchEyeOutputs(void* device);
bool EyeOutputSeen();
bool Engaged();       // the game got the focus size this session: the wrappers must stay in place
// WaitGetPoses entry (render thread): frame bookkeeping, hotkeys (shot, overlay, gaze freeze, quad <-> outer only), shot
// read-back. M4.5: in outer-only mode (hotkey or watchdog) the focus groups' tasks are not executed and SteamVR gets outer.
// `in`: what the entry knows of the frame.
struct FrameInputs {
    bool eyesParallel = false;       // both eyes look the same way (read only for [quad] bonnet_one_image)
    double benchMs = -1;             // ms since the benchmark recording started, -1 none (read for [quad] shot_bench_s)
    uint32_t benchRun = 0;           // the session's recording count
    int testStep = 0;                // the test hotkey's scenario ([debug] test_key)
    const char* testSwitches = "";   // its quad switches ("name=value,...", names of the [benchmark] sequence switches)
};
void OnFrameStart(const FrameInputs& in);
// The smoke's: tasks of eye `eye`'s focus group (their classes by GetName) through the executor's filter, on a fake
// engine: the render context, the device with its workers, the command buffers' vtable. Then the group's end.
void TestFocusTasks(int eye, void* ctx, void* device, uintptr_t bufVtable, void* const* tasks, int n);
// M5 (DFR): where the frame's focus window comes from and the left eye's window position in the 1:1 grid.
enum WindowSource { SrcNone = -1, SrcLive, SrcHeld, SrcFixed, SrcFrozen };
struct FrameWindow {
    int src = SrcNone;  // SrcNone: no focus window (quad mode off or not set up)
    uint32_t x0 = 0, y0 = 0;
};
const char* SourceName(int src);  // "live", "held", "fixed", "frozen", "" for SrcNone
// WaitGetPoses exit (render thread), every frame: the gaze (NDC per eye of the full projection, x right, y up; kept
// while frozen) places this frame's focus window, used by the focus groups and the composition. `benchmark`: a
// benchmark counts down or records, so the window stays at the fixed center unless the gaze is frozen.
FrameWindow SetGaze(bool ok, const float ndcL[2], const float ndcR[2], bool benchmark);
// Called when the frame's first eye group begins (render thread, outside this module's lock), before anything of the frame
// uses the focus window: the last moment for another SetGaze. Null: none.
using GroupsSink = void (*)();
void SetGroupsSink(GroupsSink sink);
// Submit of eye 0 (left) or 1 (right): `tex` is the game's D3D11 texture, null when it is not one. The first gives the
// D3D11 device.
void OnSubmitBegin(int eye, void* tex);
// With the focus groups running: the texture to submit instead of `tex`, the composed eye, or without the composition
// outer at the focus size (right eye: this frame's outer R copy); otherwise null (submit `tex` unchanged). `fullBounds`:
// the Submit has no texture bounds, or bounds of the whole texture.
void* PrepareSubmit(int eye, void* tex, bool fullBounds);
// One eye's views of a frame for an entry whose runtime composes them. Each texture is the whole view (no reference
// for the caller; valid until the next frame's groups run). Tangents of the view's edges off the eye's axis, x right
// and y up: left, right, up, down.
struct EyeViews {
    ID3D11Texture2D* outer = nullptr;
    ID3D11Texture2D* focus = nullptr;  // with Views4::outerOnly the outer texture, the window at layout's x0, y0
    EyeLayout layout;                  // the grid, both texture sizes and the focus window in the grid
    float outerTan[4] = {};
    float focusTan[4] = {};            // the window the focus group rendered (outerOnly: the frame's window)
};
struct Views4 {
    EyeViews eye[2];
    bool outerOnly = false;  // no focus views this frame (outer only, watchdog, a view missing): outer alone
};
// Render thread, after the frame's eye groups ran and before the next OnFrameStart: both eyes' views of this frame,
// counted as handed over in the stats, with the composition's watchdog. False: none (`why`, a static string): no eye
// groups ran (a menu), quad views off or stopped.
bool TakeViews(Views4& v, const char** why = nullptr);
// Convergence for an entry whose runtime turns the focus boxes by the distance the player looks at: each frame at outer
// L's CEndEye (render thread, the immediate context, outside this module's lock) the sink gets the scene depth round
// the aim (fixation_depth.h): `depth` a 5 x 5 R32_TYPELESS texture (valid until the next frame's), the read at texel
// (px, py) with a 3 x 3 grid of `step` texels inside `rect` (x, y, width, height), (tanX, tanY) the direction read in
// the left eye (x right, y up), depth = a + b / distance in metres. outerPx, outerPy: the texel in outer L's view (for
// the log). Without a sink none of this runs.
struct FixationRead {
    ID3D11Texture2D* depth = nullptr;
    int32_t rect[4] = {};
    int32_t px = 0, py = 0, step = 0;
    double tanX = 0, tanY = 0, a = 0, b = 0;
    int32_t outerPx = 0, outerPy = 0;
};
using FixationSink = void (*)(const FixationRead& r);
void SetFixationSink(FixationSink sink);
// Any thread: where the next reads look, as the left eye's tangents (x right, y up). Not valid: the centre of the left
// focus window of the frame.
void SetFixationAim(bool valid, float tanX, float tanY);
// Far plane of the game's linear depth used by the reads, metres (the track's by default).
void SetFixationFar(float metres);
// Quad views stopped for the process after a fault in this module (the game renders outer alone from then on).
bool Faulted();
void LogStats(bool totals);
// The eye groups' CPU per full frame (ms; 0 = none) of the latest stats interval (a benchmark's window after its end).
void LastWindowCpu(double groupMs[4]);
// Benchmark sequence ([benchmark] sequence, frame.cpp): the live switches by name, the same as their hotkeys or live
// ini keys (mvr, focus_cull, sun_effects, taa_views, taa_motion_fix, outer_only, task_profile, mvr_early, mvr_mode,
// mvr_forward, mvr_forward_depth, mvr_ms_color_skip, mvr_livetrack_skip, mvr_velocity, mvr_velocity_skip,
// mvr_gbuffer_ps, mvr_direct_extract, mvr_native_targets, follow_gaze, gaze_overlay). False: no such switch, or it is unavailable (`why`).
bool GetSwitch(const std::string& name, int& value, std::string* why = nullptr);
bool SetSwitch(const std::string& name, int value, std::string* why = nullptr);
// Any thread: the vertical field of view in radians of eye group `group` (0 outer L, 1 outer R, 2 focus L, 3 focus R) in
// the latest frame. False outside quad views.
bool ViewFovY(int group, float& radians);
// What the settings panel shows of this session: the focus groups run (on), MVR draws (mvr) and is installed, the
// outer and focus texture sizes per eye, the scene sizes under DLSS upscaling (0: none), where the latest focus window
// came from, the 1:1 grid and the focus window's size in it (grid pixels).
struct Info {
    bool on = false, mvr = false, mvrInstalled = false, dfr = true;  // dfr: the focus area is the one with eye tracking
    uint32_t outerW = 0, outerH = 0, focusW = 0, focusH = 0;
    uint32_t sceneOuterW = 0, sceneOuterH = 0, sceneFocusW = 0, sceneFocusH = 0;
    int src = SrcNone;
    uint32_t gridW = 0, gridH = 0, windowW = 0, windowH = 0;
    uint32_t fullW = 0, fullH = 0, cutX = 0, cutY = 0;  // the whole eye, and where the left eye's grid starts in it
};
Info GetInfo();
// How the focus views are drawn now (any thread, no lock): MVR off in the settings, NVIDIA's Multi-View Rendering,
// instancing, or MVR set but not drawing them (no support on the graphics card, stopped by a fault, switched off live).
enum class MultiView { Off, Nvidia, Instancing, Stopped };
MultiView MultiViewNow();
std::string Describe();   // one line for summary.txt
const char* RunSuffix();  // "_quad" while the focus groups run, else ""
void Shutdown();          // VR_Shutdown: hooks off, builder patch removed

}  // namespace qvfr::quad
