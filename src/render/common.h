// Shared proxy pieces: log, settings, paths, call counters and exception guard.
// This header does not include openvr.h, so both worlds (0.9.12 and 2.15.6) can use it.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include "fps_hud_data.h"

namespace qvfr {

namespace fs = std::filesystem;

// ---------------------------------------------------------------- time and log

double NowMs();                    // since proxy start, monotonic clock
std::string LocalTimeStamp();      // YYYYMMDD_HHMMSS
void Log(const char* fmt, ...);    // one line in the log file (with time), flushed after every line
void LogRaw(const char* text);     // without the time prefix
// An entry's copy of the log lines with "WARNING:" or "ERROR" (none by default): called on the thread that logs, with
// the finding's id for diag::Report's lines and null for the others. It must not log through Log.
using LogEcho = void (*)(const char* id, const char* line);
void SetLogEcho(LogEcho echo);
void LogFinding(const char* id, const char* line);  // Log("%s", line), echoed with `id`
std::string Narrow(const std::wstring& w);
std::wstring Widen(const std::string& s);

// ---------------------------------------------------------------- settings (qvfr.ini)

// off: no change; focus: narrow FOV at 1:1 density; outer: full FOV in a texture of the focus size.
enum class ExpMode { Off, Focus, Outer };
const char* ExpModeName(ExpMode m);

// off: no engine hooks; probe: logging hooks in the engine and in D3D11 (M4.1), the image does not change;
// quad: extra eye groups in the engine render the focus views (M4.2+); the game renders at the focus size (M4.3+).
enum class QuadMode { Off, Probe, Quad };
const char* QuadModeName(QuadMode m);
enum class FramegenMode { Off, Auto, TwoX, Repeat };  // [framegen] mode
inline constexpr const char* kFramegenModeNames[] = {"off", "auto", "2x", "repeat"};
enum class SharpeningFilter { LumaSharpen, Cas, Fxaa2, Fxaa2Cas };  // [quad] focus_sharpening_filter
inline constexpr const char* kSharpeningFilterNames[] = {"lumasharpen", "cas", "fxaa2", "fxaa2cas"};

// The diagnostic build for beta testers (CMake QVFR_DIAG_BUILD, CI's manual run): the test hotkey is on by default.
#ifdef QVFR_DIAG_BUILD
constexpr bool kDiagBuild = true;
#else
constexpr bool kDiagBuild = false;
#endif

struct Config {
    hud::Settings fpsHud;             // [fps_hud], all live
    // [runtime] (M8: what stands behind the proxy; read before the backend DLL is loaded, a change needs a restart)
    bool pathOpenXr = false;          // path=openvr: the Valve DLL; path=openxr: OpenComposite to the OpenXR runtime
    std::wstring openComposite;       // opencomposite=: OpenComposite DLL (empty = the default in x64\qvfr\opencomposite)
    bool openxrLayer = true;          // openxr_layer=: our OpenXR API layer for the gaze on the OpenXR path
    std::wstring openxrGazeLayers;    // openxr_gaze_layers=: empty = automatic, off, or more layer names (xr_layer_order.h)
    bool vectorXrAlert = true;        // vectorxr_alert=: the message box at the start while VectorXR is on
    // [proxy]
    bool wrap = true;                 // 0 = the game gets the real interfaces, the proxy only logs startup
    // [log]
    int firstCalls = 3;               // how many first calls of key methods to log with values
    int statsIntervalS = 60;          // interval of call counters and gaze state in seconds (0 = only on exit)
    bool warningBox = true;           // serious findings (diag.h) also in a Windows message box
    // [timing]
    bool csvAlways = false;           // frame timing CSV for the whole session, not only during a benchmark
    bool gpuTiming = true;            // GPU timestamps per frame phase (frames.csv, benchmark summary, stats)
    // [benchmark]
    int benchKeyMod = VK_RCONTROL;    // modifier key (VK code, 0 = none)
    int benchKey = 0;                 // start and abort key (testers: VK_F5; 0 = no hotkey, as for players)
    float benchDelayS = 5.0f;         // from key press to recording start (time to settle)
    float benchDurationS = 30.0f;     // recording length
    bool benchFreezePose = true;      // constant head pose for the game while recording
    bool benchPoseFile = false;       // the frozen pose from bench\frozen_pose.bin; written there when it is missing
    bool benchBeep = true;            // beeps: countdown start, recording start, end
    // Developers: steps "label: switch=value, ..." separated by "|"; the hotkey then runs them one after another,
    // each from the state before the sequence plus its switches (quad::SetSwitch), and restores that state at the end.
    std::string benchSequence;
    float benchSettleS = 5.0f;        // a sequence step's wait after its switches (the first step waits delay_s)
    float benchAutoStartS = 0.0f;     // > 0: the benchmark starts by itself this many seconds after the first Submit
    // [gaze]
    bool gazeRead = true;             // read gaze through IVRSystem_026 every frame
    // [experiment] (M2.5: the proxy alone changes the size and projection the game gets)
    ExpMode expMode = ExpMode::Off;
    float expFocusSize = 0.5f;        // focus window as a fraction of the eye's tangent span (both axes)
    float expCenterX = 0.0f;          // focus center as a view direction tangent (right = +), same for both eyes
    float expCenterY = 0.0f;          // up = +
    bool expPad = true;               // focus: copy the game texture 1:1 into a black full-FOV texture before Submit
    // [trace] (M3: where in the game the key OpenVR calls come from)
    bool traceCallers = false;        // log every unique call stack of the key methods once (module+RVA)
    int traceDepth = 12;              // game frames per stack (proxy frames are not counted)
    // [quad] (M4: focus views through extra eye groups in the engine)
    QuadMode quadMode = QuadMode::Off;
    int probeFrames = 3;              // probe: frames logged in full after the first in-game frame
    bool probeEngine = true;          // probe: hooks in the game engine (eye tasks, builder)
    bool probeD3D = true;             // probe: hooks in the D3D11 immediate context (draw and copy counters)
    int shotKeyMod = VK_RCONTROL;     // quad: shot of the four views (PNG + pixel differences), modifier (0 = none)
    int shotKey = 0;                  // quad: shot key (testers: VK_F4; 0 = no hotkey)
    float shotAutoS = 0.0f;           // quad: > 0 = one shot this many seconds after the first frame with focus groups
    bool shotFull = false;            // quad: shot PNGs at full resolution (else half)
    float shotBenchS = 0.0f;          // quad: > 0 = a shot every this many seconds of each benchmark recording
    // quad, M8.5: preset=quality|balanced|performance gives the defaults of peripheral_multiplier and the four
    // *_section keys; a key given in the ini wins. balanced = the mbucchia defaults below.
    std::string preset = "balanced";
    // quad, M7: the settings of the mbucchia Quad-Views-Foveated layer (names, meaning, defaults and ranges).
    // Densities multiply each dimension of the SteamVR size (the 1:1 grid); sections are fractions of the eye's
    // tangent span; offsets are NDC of the full eye projection, horizontal mirrored (+ = away from the nose).
    float peripheralMultiplier = 0.5f;  // outer density
    float focusMultiplier = 1.0f;       // focus density (> 1 = supersampling)
    float focusSectionX = 0.35f;        // focus window with DFR (follow_gaze=1 at the start of the VR session)
    float focusSectionY = 0.35f;
    float fixedSectionX = 0.5f;         // focus window with FFR (follow_gaze=0 at the start of the VR session)
    float fixedSectionY = 0.45f;
    float focusOffsetX = 0.0f;          // DFR: window center = gaze + offset
    float focusOffsetY = 0.0f;
    float fixedOffsetX = 0.0f;          // FFR (and DFR without a valid gaze): window center = straight ahead + offset
    float fixedOffsetY = 0.0f;
    float smoothen = 0.2f;              // smoothen_focus_view_edges: blend band per side, fraction of the shown focus
    bool focusSharpening = false;  // focus_sharpening (live): on the finished focus image, at the composition
    SharpeningFilter focusSharpeningFilter = SharpeningFilter::LumaSharpen;  // focus_sharpening_filter (live)
    float focusSharpeningStrength = 0.25f;                                   // focus_sharpening_strength (live), 0..1
    bool followGaze = true;           // quad: the focus window follows the gaze every frame (DFR, M5); 0 = fixed (FFR)
    int mirrorsEvery = 1;             // quad: the car's mirrors drawn in every n-th frame (mirror_rate.h)
    float gazeHoldS = 0.6f;           // quad: invalid gaze: the last valid one for this long, then the fixed center
    bool quadCompose = true;          // quad: the proxy composes outer and focus into one grid-size image per eye (M4.4)
    int quadMarginPx = 0;             // quad: hidden band at the focus edge (guard band), grid pixels; not in mbucchia
    // [crop] (view_crop.h): the sides of each eye the game does not render, percent of the eye's width or height, 0..40.
    bool crop = false;
    int cropTop = 0, cropBottom = 0, cropOuter = 0, cropInner = 0;  // outer = the temple side, inner = the nose side
    // Pre-M7 keys, still read with a warning: focus_size (sets the sections and peripheral_multiplier when those are
    // not given), center_x/center_y (tangents added to the fixed center) and feather_px (the old edge curve).
    float quadCenterX = 0.0f;
    float quadCenterY = 0.0f;
    bool legacyEdge = false;          // feather_px given without smoothen_focus_view_edges
    int quadFeatherPx = 0;            // with legacyEdge: blend band inside the margin, grid pixels
    // [debug] (M4.5 tools; quad mode)
    bool overlay = false;             // debug overlay in the composed image at start (blend band edges, gaze point)
    int overlayKeyMod = VK_RCONTROL;  // overlay on/off hotkey
    int overlayKey = 0;               // testers: VK_F8 (debug hotkeys are off for players, M8.5)
    int freezeKeyMod = VK_RCONTROL;   // freeze/unfreeze the gaze point
    int freezeKey = 0;                // testers: VK_F7
    int outerKeyMod = VK_RCONTROL;    // quad <-> outer only: the focus groups do not run, SteamVR gets outer alone
    int outerKey = 0;                 // testers: VK_F11
    int gazeKeyMod = VK_RCONTROL;     // focus window: follow the gaze (DFR) <-> fixed (FFR)
    int gazeKey = VK_F1;
    // Clones of the engine's eye-size targets (M7.3, M7.4): 1 = on at start; the hotkey switches.
    bool clones = true;
    int clonesKeyMod = VK_RCONTROL;
    int clonesKey = 0;                // testers: VK_F10
    // Focus culling (M9.3): the focus groups draw a scene set culled for the focus window; the hotkey switches.
    bool focusCull = true;
    int cullKeyMod = VK_RCONTROL;
    int cullKey = 0;                  // testers: VK_F9
    // The game's sampler descriptions in the log (samplers.h). [debug] sampler_log; a change needs a restart.
    bool samplerLog = true;
    // Crepuscular rays and lens flares of the focus views taken from outer (sun_fx.h); the hotkey switches.
    bool sunEffects = true;
    int sunKeyMod = VK_RCONTROL;
    int sunKey = 0;                   // testers: VK_F3
    // Live: the focus views' car paint reflects outer's bonnet reflection image of the eye (sun_fx.h).
    bool bonnetFromOuter = true;
    // Live, with bonnetFromOuter: both eyes' car paint reflects one image, the right eye's (sun_fx.h).
    bool bonnetOneImage = true;
    // The live track's section meshes without the game's fill-in outside the track (live_track_mesh.h); a change works
    // from the next track load.
    bool liveTrackFix = true;
    // Own TAA history of the focus views (taa_views.h, dlaa-plan D2); the hotkey switches.
    bool taaViews = true;
    int taaViewsKeyMod = VK_RCONTROL;
    int taaViewsKey = 0;              // testers: VK_F2
    // The focus views' TAA resolve keeps its history while the image moves (taa_views.cpp, kTaaMotion: the game's
    // resolve drops it above 1% of the view per frame, which a focus view passes at a third of outer's head speed and
    // more with DFR; alpha-tested leaves thinned out). The hotkey (taa_views_modifier + taa_motion_fix_key) switches.
    bool taaMotionFix = true;
    int taaMotionFixKey = 0;
    // The scan of the game exe (hooks.h); a change needs a restart. resolve_table=0: the values come from the scan as
    // on a build the mod was not checked on. resolve_fail: items, or the check "camera_check", that fail on purpose
    // (also takes the values from the scan). resolve_test=1: each start of the game runs the next scenario of the
    // scan test (hooks.cpp, kTestScenarios).
    bool resolveTable = true;
    std::string resolveFail;
    bool resolveTest = false;
    // Execute time of every task of the eye groups, one log line per group with the stats (M9 step 4 diagnostics).
    bool taskProfile = false;
    // Seconds between two frames whose constant buffers are compared between the eyes (eye_consts.h), 0 = off (live).
    int eyeConstants = 0;
    // The proxy's own CPU time in its D3D11 detours and the task hook, one log line per eye group with the stats
    // (hook_prof.h, mvr_optimizations O1 step 0 diagnostics).
    bool hookProfile = false;
    // Sampling CPU profiler (cpu_profile.h). Live.
    int cpuProfileKeyMod = VK_RCONTROL;
    int cpuProfileKey = 0;
    float cpuProfileDurationS = 30.0f;
    // [cpu] isolate_main_thread: isolate render thread onto its own physical core via Win32 CPU Sets (live).
    bool cpuIsolateMain = false;
    // Live: the frame generation inputs (framegen_source.h) are made without a frame generator, for tests.
    bool framegenInputs = false;
    // Live: test_modifier + this key saves frames for --framegen-replay (framegen_capture.h).
    int framegenCaptureKey = 0;
    // O1: binds whose views all map to themselves skip the clones' lock, 0..3 (clones.h SetMapCache).
    int clonesMapCache = 2;
    // With the hook profile off: detours skip its thread state, shader memos hash addresses (hook_prof.h SetFast).
    bool hookFast = true;
    // O1: an MVR draw binds its t21..t26 only when they changed (mvr_pass.h SetBindSkip).
    bool mvrBindSkip = true;
    // O1 step 3: where an MVR draw takes its PS state, 0..2 (mvr_pass.h SetStateTrack).
    int mvrStateTrack = 1;
    // A viewport the engine sets for an original while a smaller clone is bound is scaled to the clone (M7.4).
    bool clonesViewportFix = true;
    // In an eye group with clones every bind, clear and copy of a cloned original goes to its clone, and in the other
    // eye groups a clone goes back to its original (M7.4: engine passes that keep their own D3D11 views).
    bool clonesBindFix = true;
    // Each shot also saves every focus clone as focus L left it (M7.4 diagnostics; the read-back stalls the game for
    // about 3 s).
    bool shotClones = false;
    // [mvr] mode=mvr (default), instancing or off: focus's views drawn in outer's passes (docs/mvr.md), through NVIDIA
    // Multi-View Rendering where the graphics card has it, else through doubled instances (mvrInstancing: on every
    // card). Off turns the three below off; a change needs a restart. On a graphics card without the support for either
    // the patches stay off by themselves.
    bool mvr = true;
    bool mvrInstancing = false;
    // NVIDIA Multi-View Rendering, gate B6 (mvr_vs.h): the game's vertex shaders patched and made through NVAPI.
    // [debug] key for development (with [mvr] mode not off); a change needs a restart.
    bool mvrVsPatch = true;
    // B20 K1 (mvr_vs.h): the patched vertex shaders also take view 0's transform from slot 3, only while its key row
    // holds the magic value (view 0 draws as before otherwise). [debug] mvr_vs_view0; a change needs a restart.
    bool mvrVsView0 = true;
    // Gate B9b (mvr_ps.h): with mvr_vs_patch, the game's pixel shaders that read screen inputs or screen textures are
    // patched for an extra MVR view (view 0 draws as before). [debug] key; a change needs a restart.
    bool mvrPsPatch = true;
    // Gate B8 (mvr_pass.h): with mvr_vs_patch, outer's G-buffer pass of each eye draws focus too (MVR, view 1) and
    // the focus groups skip theirs. [debug] key; a change needs a restart. The hotkey switches (live).
    bool mvrGbuffer = true;
    int mvrKeyMod = VK_RCONTROL;
    int mvrKey = 0;                   // testers: VK_END
    // Live: view 1's matrix moves outer's TAA jitter to focus's own (else focus gets outer's, scaled; gate B7).
    bool mvrJitterFix = true;
    // Live hotkey (mvr_modifier + mvr_mode_key, read from mvr_late_key when absent; testers: VK_NEXT), diagnosis of
    // the B8 flicker: the focus groups run their own G-buffer pass and get outer's on top of it afterwards.
    int mvrModeKey = 0;
    // Live: the stash's depth made conservative for focus's later LESS_EQUAL passes (forward, velocity): the farthest of
    // its 3 x 3 neighbourhood (dilate), plus mvr_depth_slope pixels' worth of its local slope, plus this many float steps.
    int mvrDepthBias = 32;
    // Live: at least so many millimetres farther (mvr_depth_mm), for the passes that the engine draws with its own matrices of
    // another recording of the scene: the velocity passes, outer R's forward pass over the depth of the four views.
    float mvrDepthMm = 1.0f;
    float mvrDepthSlope = 0.0f;
    bool mvrDepthDilate = true;
    // Live: MVR forward step 1 (docs/mvr.md B9a): focus L's SSAO and lights (1) or its SSAO only (2) run in outer L's
    // group, before its CPhase3Render, and the focus group skips them; 0 off. Diagnosis of the flicker: 3 the swap and
    // both CBeginEye only, 4 SSAO early and again in the focus group, 5 SSAO early and the G-buffer filled again in the
    // focus group. The hotkey (mvr_modifier + mvr_early_key; testers: VK_HOME) cycles 0..5. mvr_map_key (testers:
    // VK_INSERT): a task map of the next frame in the log.
    int mvrEarly = 1;
    int mvrEarlyKey = 0;
    int mvrMapKey = 0;
    // DLSS SR in quad views (dlaa-plan S2.1, sr_probe.h): sr_probe_modifier + sr_probe_key (testers: VK_DELETE) reads the
    // constant buffers of the next frame's draws in the eye groups and logs the ones that hold a render, view or game
    // size (0 = off; the instanced draw hooks only exist with a key set).
    int srProbeKeyMod = VK_RCONTROL;
    int srProbeKey = 0;
    // DLSS SR in quad views (sr_cb.h): the constants of the passes after the TAA resolve set to the view size (live);
    // sr_probe_modifier + sr_cb_fix_key toggles it (testers: VK_PRIOR).
    bool srCbFix = true;
    int srCbFixKey = 0;
    // Live: a shot compares focus L's own G-buffer pass with outer's stash (B8); 0 = the shot shows the frame as it runs.
    bool mvrShotCompare = false;
    // Live, gate B9c (mvr_pass.h): with mvr_early=1 and mvr_ps_patch, a shot also runs outer L's forward pass
    // (CPhase3Render) with MVR and compares view 1 with focus L's own forward pass.
    bool mvrForwardTest = false;
    // Live, gate B9d (mvr_pass.h): with mvr_early=1 and mvr_ps_patch, every frame outer L's and outer R's forward pass
    // draws focus's with MVR and the focus groups skip theirs; the hotkey (mvr_modifier + mvr_forward_key; testers:
    // VK_DELETE) toggles it.
    bool mvrForward = true;
    int mvrForwardKey = 0;
    // Live: the depth the live forward pass leaves in focus's clone (the game's later passes test against it): 0 as MVR
    // drew it, 1 plus mvr_depth_bias float steps, 2 conservative like the G-buffer stash (dilate, slope, bias), 3 as
    // drawn with the velocity passes (focus's, and outer's in the corner layout) on a conservative copy (mvr_pass.h).
    // The hotkey (mvr_modifier +
    // mvr_forward_depth_key; testers: VK_PRIOR) cycles them.
    int mvrForwardDepth = 3;
    int mvrForwardDepthKey = 0;
    // Live: frame generation on the OpenXR path (framegen.h). [framegen] mode: off, auto, 2x; repeat for developers.
    // Automatic: 2x below belowPercent of the refresh, the full rate again with headroomPercent more (framegen_auto.h).
    FramegenMode framegenMode = FramegenMode::Off;
    int framegenBelowPercent = 95;
    int framegenHeadroomPercent = 25;
    // Live: the motion of what the game gives no vectors for, from the optical flow unit of NVIDIA's cards
    // (framegen_flow.h).
    bool framegenFlow = true;
    // Live, [debug] framegen_head, framegen_sharp: the generated frames drawn from the eyes' place then; read sharp.
    bool framegenHead = true, framegenSharp = true;
    bool FramegenWarps() const { return framegenMode == FramegenMode::Auto || framegenMode == FramegenMode::TwoX; }
    // Automatic goes by the GPU times also without [timing] gpu.
    bool GpuTimes() const { return gpuTiming || framegenMode == FramegenMode::Auto; }
    // [debug] test_modifier + test_key (testers, live): one hotkey steps through the scenarios of the current in-game
    // test (common.cpp kTestScenarios: each sets live settings over the ini's; step 0 is the ini as it is). The
    // diagnostic build (kDiagBuild) has right Ctrl + F7 without an ini entry; the normal one has no scenarios, so there
    // test_key does nothing.
    int testKeyMod = VK_RCONTROL;
    int testKey = kDiagBuild ? VK_F7 : 0;
    // Live (docs/mvr.md B10, mvr_motion.h): with the live forward, DLSS gets the focus views' motion vectors made from
    // outer's (the geometry the focus image shows) in place of the focus velocity pass's. The hotkey (mvr_modifier +
    // mvr_velocity_key; testers: VK_PAUSE) toggles it.
    bool mvrVelocity = true;
    int mvrVelocityKey = 0;
    // Live (docs/mvr.md B11, mvr_pass.h): with mvr_velocity, the focus groups' velocity pass gets those vectors written
    // into its target at its first draw and skips its draws (CPU). The hotkey (mvr_modifier + mvr_velocity_skip_key)
    // toggles it.
    bool mvrVelocitySkip = true;
    // Live ([debug] mvr_outlier_px, shaders/mvr_motion.hlsl): an outer texel whose motion is more than this many outer
    // pixels off the shortest depth-matching one around it counts as an outlier; 0 = off. High enough to leave the road
    // at a nearby car's tyres alone (same depth, tens of pixels more motion) and still catch vectors hundreds of pixels off.
    float mvrOutlierPx = 128.0f;
    // Live ([debug] mvr_outer_vel_cons, mvr_pass.h mvr_forward_depth): in mode 3 and the corner layout (B20) outer's
    // velocity pass draws on a conservative copy of outer's forward depth (off: the night artefacts of 2026-11-17).
    bool mvrOuterVelCons = true;
    int mvrVelocitySkipKey = 0;
    // Live (docs/mvr.md B13, mvr_pass.h): the G-buffer pass's patched pixel shaders get view 1's rows and the live track
    // map read in the focus window, as in the forward pass. The hotkey (mvr_modifier + mvr_gbuffer_ps_key) toggles it.
    bool mvrGbufferPs = true;
    int mvrGbufferPsKey = 0;
    // Live (docs/mvr.md B15, mvr_pass.h): the G-buffer pass's corners of slice 1 go straight into focus's clones instead
    // of through the stash. The hotkey (mvr_modifier + mvr_direct_extract_key) toggles it.
    bool mvrDirectExtract = true;
    // B20 K2 (mvr_pass.h): with outer smaller than the game's size, outer's G-buffer pass in the corner layout.
    // [debug] mvr_corner (live from the ini).
    bool mvrCorner = true;
    int mvrDirectExtractKey = 0;
    // Live (docs/mvr.md B17, mvr_pass.h): the G-buffer pass's targets become the game's own two-slice arrays (no copy
    // of slice 0 in or back). The hotkey (mvr_modifier + mvr_native_key) toggles their use (off: copies as before).
    bool mvrNativeTargets = true;
    int mvrNativeKey = 0;
    // Live (docs/mvr.md B12, mvr_pass.h): with MSAA the live forward pass skips focus's color copy into slice 1 when it
    // cleared its depth first. The hotkey (mvr_modifier + mvr_ms_color_skip_key) toggles it.
    bool mvrMsColorSkip = true;
    int mvrMsColorSkipKey = 0;
    // Restart only (docs/mvr.md B12 step 5, mvr_pass.h): with MSAA the forward pass's targets become three-slice arrays,
    // outer R draws focus R into slice 2, and focus's clones of them are slices 1 (focus L) and 2 (focus R) of the
    // array itself (no copy out of the corner).
    bool mvrMsSlices = true;
    // Restart only (mvr_pass.h): the live forward pass draws into targets of another size (the 1/2 size particles) with
    // two views when their focus clones allow it.
    bool mvrForwardOther = true;
    // Restart only (mvr_pass.h): a focus group takes outer's G-buffer only in frames whose forward also comes from
    // outer.
    bool mvrGbufferWithForward = true;
    // Restart only (docs/mvr.md B20 K5b, mvr_pass.h): in the corner layout without DLSS SR (focus at the game's size) the
    // G-buffer pass's colors become three-slice arrays whose slices 1 and 2 are focus L's and focus R's clones of them
    // (no extract copy), and the pass's other copies get three slices (outer R draws view 1 into slice 2).
    bool mvrGbufferSlices = true;
    // Restart only (docs/mvr.md B20 K4): the original bytecode of every pixel shader the MVR PS patch changes goes to
    // x64\qvfr\ps_dump\<checksum>.dxbc (for a disassembly: how the game's forward PS read their screen textures).
    bool mvrPsDump = false;
    // Live (docs/mvr.md B19, mvr_pass.h): a focus group skips its own live track map (CLiveTrackBuildCommandThread and
    // CLiveTrackRender) when its G-buffer and forward come from outer. The hotkey (mvr_modifier +
    // mvr_livetrack_skip_key) toggles it.
    bool mvrLiveTrackSkip = true;
    int mvrLiveTrackSkipKey = 0;
    // Live: view 1 of outer's G-buffer and forward passes reads focus's own live track map, drawn early in outer's
    // group right before outer's G-buffer pass (mvr_pass.h EarlyMapWanted); off: outer's map read in the focus window,
    // which with DLSS SR has outer's render size.
    bool mvrLiveTrackEarly = true;
    // Live, with mvrLiveTrackEarly: outer's own CLiveTrackRender draws focus's map too, as view 1 of MVR (mvr_pass.h
    // SetLiveTrackMvr), and the early run is skipped; with DLSS SR or outer in its own clones the early run draws it.
    // 2 (diagnosis): the pass runs into scratch textures, the early run draws focus's map as before, and every 5 s a
    // shot compares both per eye and target (mvr_pass.h SetLiveTrackMvr).
    int mvrLiveTrackMvr = 1;
    // Live: outer L's live track, G-buffer and forward passes draw outer R and focus R too, and outer R's group skips
    // recording and drawing them (mvr_pass.h SetFourViews). 0: each eye draws its own; 1: without the forward pass; 2, 4:
    // drawn as with 0, only what would keep them from it is counted.
    int mvrFourViews = 3;
    bool mvrFourMvr = true;  // Live: their focus by Multi-View Rendering (mvr_pass.h SetFourPairs)
    // Live (O3, docs/mvr_optimizations.md): outer's CForwardRender draws focus's transparent objects as view 1 of MVR
    // and the focus group records its forward without objects and without culling (mvr_pass.h SetForwardTransparent).
    int mvrForwardTransparent = 2;
    // Live: the focus group keeps the queue's objects drawn after the velocity pass (late_queue.h), which outer's MVR part
    // does not draw, and frames with low-resolution objects go through O3 too (mvr_pass.h SetForwardTransparentLate).
    bool mvrForwardTransparentLate = true;
    // O2 step 2 (diagnosis, docs/mvr_optimizations.md): a focus group whose G-buffer and forward come from outer gets
    // an empty draw queue before its CForwardBuildCommandThread (focus loses its transparent objects).
    bool mvrEmptyQueue = false;
    // O2 step 3 (diagnosis): once per stats window the draw queue of outer L's and focus L's forward pass by object
    // class, layer and flags, in the log.
    bool queueBreakdown = false;
    // O2 step 3: focus's forward recording skips its velocity sub-passes' submits after the first draw when its
    // velocity comes from outer (fwd_rec.h).
    bool mvrVelocityRecordSkip = true;
    // [dlaa] (prototype: NVIDIA DLSS in DLAA mode replaces the game's TAA resolve; needs TAA on in the game and a
    // proxy built with the DLSS SDK)
    bool dlaa = false;                // mode=dlaa or dlss (a change needs a restart)
    // mode=dlss (dlaa-plan S1 in stereo, S2 in quad views): the scene renders at a render scale of each view's size into
    // the clones (sr.h, clones.h scene sets) and DLSS Super Resolution scales it to the view's size at the TAA resolve.
    // Quad views: outer_render_scale and focus_render_scale, each render_scale when absent. With mode=dlaa every scale is
    // 1. Where the scales are live (livecfg::RenderScalesLive) so is the choice between dlaa and dlss, and the SR passes
    // stay once on. dlaaSr is how the game started.
    bool dlaaSr = false;
    float dlaaRenderScale = 0.67f;
    float dlaaOuterRenderScale = 0.67f;
    float dlaaFocusRenderScale = 0.67f;
    // [dlaa] upscaler (live): 0 dlss, 1 fsr (AMD FSR 4 where the GPU has it, else 3.1, fsr.h).
    int dlaaUpscaler = 0;
    int dlaaFsrVersion = 0;           // [dlaa] fsr_version (a change needs a restart): 0 the newest the runtime offers, 3 the newest FSR 3.x
    float dlaaFsrSharpness = 0.0f;    // [dlaa] fsr_sharpness (live): FSR's own sharpening, 0 = off .. 1
    // FSR's depth: the game's linear depth (view z / far) as reversed depth with an infinite far plane,
    // near / (linear * far); FSR then reads view z in metres. In metres (live); fsr_far 0: the game's far plane of the
    // same frame (far_plane.h).
    float dlaaFsrNear = 0.015f;
    float dlaaFsrFar = 0.0f;
    int dlaaPreset = 0;               // DLSS render preset hint for DLAA: 0 = DLSS default, 10 = J, 11 = K, ...
    int dlaaOuterPreset = 6;          // quad views: outer_preset (F when absent) and focus_preset (preset when absent), live
    int dlaaFocusPreset = 0;
    float dlaaJitterScaleX = 0.5f;    // DLSS jitter in pixels = the engine's projection offset * scale
    float dlaaJitterScaleY = -0.5f;
    bool dlaaMvJittered = false;      // the engine's motion vectors include the jitter
    int dlaaJitter = 2;               // jitter sequence while DLSS runs (jitter_seq.h): 0 game, 1 full 8, 2 NVIDIA's phases
    // Texture mip bias while DLSS runs (samplers.h), live: log2(view's render scale) - 1 + offset over the game's.
    bool dlaaMipBias = true;
    float dlaaMipBiasOffset = 0.0f;
    float dlaaExposureScale = 1.0f;   // scale of DLSS's auto exposure (below 1 keeps more of the lights' brightness)
    float dlaaBiasMask = 0.0f;        // DLSS bias-current-color mask value on the displays (stencil 0x88; 0 = no mask;
                                      // diagnostic: DLSS 310.9 preset K ignores it)
    // displays_after_dlss, live: the displays drawn again after DLSS or FSR, mirrors and warning lights from the current
    // frame (display_redraw.h, CSDisplays); off = all of them as DLSS or FSR made them.
    bool dlaaDisplays = true;
    bool dlaaSkipLocks = true;        // skip the engine's TAA locks pass while DLAA replaces the resolve
    int dlaaKeyMod = VK_RCONTROL;     // DLAA <-> the game's TAA (A/B comparison)
    int dlaaKey = 0;                  // testers: VK_F6
    // [dlaa] windscreen_depth (live, not in the default ini; quad mode, also with the game's TAA): the windscreen glass
    // tests a copy of the scene's depth made farther within this radius in render pixels (windscreen.h); 0 = the game's
    // depth (with DLSS SR its copy made at the sharpen); 0..3.
    int windscreenDepth = 1;
    // [nr] (prototype NR-P1, dlaa-plan D7; not in the default ini): 0 off, 1 focus = after DLAA the focus views go
    // through the NR bridge (nr.h; step 1: passthrough without a model); 2 final = the finished focus images at the
    // composition (motion vectors and depth from DLAA). Live, like its hotkey.
    int nrMode = 0;
    int nrKeyMod = VK_RCONTROL;  // NR on/off (A/B)
    int nrKey = 0;
    int nrTestKey = 0;           // with nrKeyMod: the next step of the built-in NR test sequence (nr.cpp kSteps)
    bool nrModel = true;        // false: the bridge only copies (passthrough test)
    // Model tuning (nr-bridge's names): a change recreates the model instances.
    float nrIntensity = 1.0f;
    int nrStyle = 0;
    int nrPreset = 0;
    bool nrAutoMask = true;      // DLSSNR.UseAutoMask
    bool nrUiCorrection = true;  // DLSSNR.UICorrection
    // DLSSNR.LocalToneStrength, LocalStructureStrength (0..2) and SkinStructureStrength (0..1, -1 = the model's own).
    float nrLocalTone = 1.0f, nrLocalStructure = 1.0f, nrSkinStructure = -1.0f;
    // 1: a change of intensity, local tone, local structure or skin structure goes into the next evaluations without
    // new model instances (smooth sliders, if the model reads them there); 0: new instances.
    bool nrLiveTuning = true;
    // 0 off, 1 the focus views show the model's edit instead of the image: grey = unchanged, lighter or darker =
    // what the model changed (x20, in the model's units).
    int nrDebug = 0;
    float nrStrength = 1.0f;     // the model's edit x this (DXL's "Self Layers"; 1 = as the model made it)
    bool nrOuter = true;         // mode=final: the outer images through the model too (no tone step at the focus edge)
    bool nrBatch = true;         // mode=final: all images of a frame in one atlas, one evaluation of the model
    // batch=1: the outer images go into the atlas at 1/nrOuterStep of their size per axis ([nr] outer_resolution, 1 =
    // full, 0.5 = half); the model's edit is enlarged back onto them.
    int nrOuterStep = 2;
    // The outer images' centre part that goes through the model, percent per axis ([nr] outer_area 0.5..1); outside it
    // the model's edit fades out (the far periphery keeps the game's image).
    int nrOuterAreaPct = 100;
    // batch=1: the outer images in an atlas of their own and a second evaluation ([nr] outer_atlas=separate): the focus
    // looks as without the outer (the model judges the light of its whole input), for about 1 ms more; shared (default)
    // puts them with the focus images.
    bool nrOuterSeparate = false;
    // Into the model: DLAA's HDR color * input_scale (0.002 = the scale the game's TAA gives its color), tonemap 0 none, 1 Reinhard,
    // 2 Reinhard and 2.2 gamma (a display-like image); undone after the model.
    float nrInputScale = 0.002f;
    int nrTonemap = 2;
    int nrTransfer = 1;          // back from the model: 1 ratio (output / input on the HDR image), 0 inverse
    bool nrMotion = true;        // the game's motion vectors (0: zero vectors)
    // Depth into the model: 0 constant 0.5 (as nr-bridge), 1 the game's linear TAA depth, 2 reversed device-like
    // depth depth_k / linear. A change recreates the model instances.
    int nrDepth = 0;
    float nrDepthK = 2e-5f;
    // Fixed for the session: 0 auto (the driver's NGX core, then the model directly), 1 core, 2 model directly.
    int nrNgx = 0;
    unsigned long long nrAppId = 0x24480451ull;  // NGX application id (nr-bridge's default)
    // [panel] the settings panel in the headset: hotkey (modifier + key, VK codes) and its place in the
    // seated space: width, distance ahead of and drop below the seated origin, tilt towards the eyes (degrees).
    int panelKeyMod = VK_RCONTROL;
    int panelKey = VK_F2;
    float panelWidthM = 0.57f;  // the tabs, the rows and the values right of them
    float panelDistanceM = 0.55f;
    float panelDownM = 0.12f;
    float panelTiltDeg = 15.0f;
    // [test] (not in the default ini; used by qvfr_proxy_smoke --fault)
    int testFaultFrames = 0;          // > 0: deliberate access violation in the diagnostics at this proxy frame
};

const Config& Cfg();
// The entry that reads the settings (the proxy's ini_config.h) writes them here; the render modules only read Cfg().
Config& WritableCfg();
// The DLSS render scales change while the game runs: in quad views in any game started with DLSS (with mode=dlaa the
// first one below 1 turns DLSS SR on, quad.cpp), in stereo only in one started with mode=dlss (SR's hooks must be in
// before the game makes its targets).
bool RenderScalesLive(const Config& c);
// Some view renders below its size at these scales (the settings app's limit for DLAA).
bool Upscales(float outer, float focus);

fs::path ModuleDir();                 // folder of the proxy DLL (the game's x64\)
fs::path BaseDir();                   // %QVFR_HOME% (tests) or x64\qvfr; %TEMP%\ams2-qvfr when x64\qvfr is not writable
// An entry's own folder in place of BaseDir's default (the log, the resolver's memory), before anything logs; when it is
// not writable, BaseDir's default.
void SetBaseDir(const fs::path& dir);
bool BaseDirIsFallback();             // BaseDir is the %TEMP% fallback
// The upscalers' runtime files (nvngx_dlss.dll, AMD's FSR DLLs, DLSS5's loader and model): x64\qvfr, or an entry's own
// folder set before render::Install.
void SetRuntimeDir(const fs::path& dir);
fs::path RuntimeDir();
std::string RuntimeDirName();         // RuntimeDir for messages: x64\qvfr, or the entry's folder in full
// A second folder for AMD's FSR DLLs, taken when RuntimeDir lacks them (an entry's host's own copies); empty: none.
void SetFsrSpareDir(const fs::path& dir);
fs::path FsrSpareDir();
fs::path LogDir();
fs::path LogFile();                   // this session's log
fs::path IniFile();                   // qvfr.ini
fs::path BenchDir();

// ---------------------------------------------------------------- method call counters

void TraceCall(int iface, int method);  // called from the generated wrappers
void LogCallStats(bool totals);          // increments since the previous call, or totals

// ---------------------------------------------------------------- exception guard

// Proxy diagnostics (everything except forwarding calls) run inside Guarded. An SEH exception disables
// diagnostics for the rest of the session, and the game keeps talking to the real OpenVR.
extern std::atomic<bool> g_diagDisabled;
void ReportGuardFault(const char* where, unsigned long code);

template <class F>
void Guarded(const char* where, F&& f) {
    if (g_diagDisabled.load(std::memory_order_relaxed)) return;
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        ReportGuardFault(where, code);
    }
}

}  // namespace qvfr
