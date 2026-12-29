// NVIDIA Multi-View Rendering of the G-buffer in the game, gate B8 (docs/mvr.md).
//
// With [debug] mvr_gbuffer=1 (needs mvr_vs_patch=1 and the executor patch), each frame the engine's run of the G-buffer
// pass (CPhase1Render) of outer L and of outer R also draws that eye's focus:
// - every render target and depth target the pass binds or clears goes to a two-slice copy (Texture2DArray, views on
//   both slices); MVR is on with 2 views and VS constant buffer slot 3 holds view 1's matrix M and clip planes;
// - view 1 is the eye's focus: its projection (the focus window, with focus's own TAA jitter instead of outer's) in
//   the top-left corner of slice 1 at the focus clones' size, cut by the window's clip planes;
// - a VS the patch did not make draws with one view (VSSetShader hook); a game call that clears VS slot 3 gets the
//   module's buffer back (VSSetConstantBuffers hooks). No per-draw hook.
// The MVR part ends at the pass's first bind without an outer-size target (the sun masks at 1/4 size, which read the
// linear depth) or with the task: MVR off, slice 0 copied into the game's targets, the corner of slice 1 into the
// eye's stash in the focus clones' formats (colors by copy, the depth by a short pass with SV_Depth). The rest of the
// task draws the masks into the game's targets without MVR; they are stashed too.
// The focus group of that eye then skips its CPhase1BuildCommandThread and CPhase1Render (Finish only, as in outer
// only mode: the pair builds and replays the group's own command buffers, so the replay count stays balanced) and gets
// the stash in its clones instead: the G-buffer as copied, the masks as outer's read in the focus window (the sun
// effects of the focus views come from outer anyway, sun_fx.h). Each task runs at most once per frame (a replay
// releases a reference of its buffer; running one twice crashed the game in the first B7 build).
// With [mvr] mode=instancing (mvr_vs.h) there is no Multi-View Rendering: a draw with two views gets twice its instances
// (DrawViews, and the module's instanced draw detours), the patched VS takes the view from the instance number and sends
// view 1 to its slice through viewport 1, focus's corner, with M alone mapping to its whole clip space (no clip planes).
// View 0 keeps the game's viewport, so the corner layout needs no transform of it.
// Without clones ready, the focus projection or the eye's stash of this frame, the focus group runs its own pass.
// In a shot frame the focus groups run their own pass and the shot compares focus L's with the stash.
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

#include "shots.h"

namespace qvfr::mvrpass {

using JitterFn = bool (*)(float out[2]);
// The engine's TAA projection offset of the current frame (dlaa::FrameJitter); without it view 1 keeps outer's jitter.
void SetJitterSource(JitterFn fn);
// VR_Init in quad mode, once per process, with the VS patch installed and the executor patched. False: off.
bool Install();
// B20 K2 (docs/mvr.md): the sizes of this VR session, as given to clones::SetSizes. With outer smaller than the game's
// size (it draws into its own clones) outer's G-buffer pass runs in the corner layout ([debug] mvr_corner): the copies
// are at the slices' size, the game's size, view 0 (outer) lies in the top-left corner of slice 0 (its gated transform
// in VS slot 3, mvr_vs.h) and view 1 (focus) in the top-left corner of slice 1, the whole slice when focus is at the
// game's size. At the end slice 0's corner goes back into outer's clones and slice 1's into focus's targets: its clones,
// or the engine's own textures when focus is at the game's size. B20 K3, K4: the early SSAO and lights and the forward
// pass from outer (B20 K5: multisampled on outer slice arrays) run in that layout too, and so does what stands on them (B11,
// B13, B19). With focus at the game's size, outer smaller, mvr_corner and mvr_forward, the clones get an identity focus
// set (clones::SetFocusIdentity) so that focus R has twins of the engine's textures outer R's group writes for it. With all
// three sizes the same, focus gets clones of its own at that size (clones::SetFocusOwn): the passes run as with a smaller
// focus.
void SetSizes(uint32_t gameW, uint32_t gameH, uint32_t outerW, uint32_t outerH, uint32_t focusW, uint32_t focusH);
// DLSS SR in quad views (docs/dlaa-plan.md S2.2): the render sizes of outer's and focus's scene phases, as given to
// clones::SetSceneSizes (0 = no SR). While SetSrActive says DLSS runs in this frame, the G-buffer pass takes them in
// place of the view sizes: outer draws into its scene clones (the corner layout whenever they are smaller than the
// game's size, the slices at the larger of the two render sizes per axis), focus's targets are its scene clones (else
// its view-size clones, else the engine's textures), and focus's jitter is over its render size. The early SSAO and
// lights and the forward pass from outer run then too (B20 K3, K4): the opaque forward lies before the TAA resolve, so
// it writes focus's scene clones (focus R twins of them, clones::WantTwin).
void SetSceneSizes(uint32_t outerW, uint32_t outerH, uint32_t focusW, uint32_t focusH);
// Render thread, at the frame start: the groups use the scene sets in this frame (clones::SetSrActive).
void SetSrActive(bool on);
// B20 K2, from the clones' RSSetViewports hook before the real call (render thread): in the corner layout, while a
// patched VS draws, viewports at outer's size (top left 0, 0) become the slices'. True: `vps` changed. `caller`: the
// game's call (logged with the first viewports of other sizes, which make the pass fall back).
bool MapViewports(ID3D11DeviceContext* c, UINT n, D3D11_VIEWPORT* vps, void* caller = nullptr);
// First Submit: the module's D3D11 hooks on the immediate context (VSSetShader, VSSetConstantBuffers(1), the
// instanced and indirect draws; the plain draws come from sun_fx).
void InstallD3DHooks(ID3D11DeviceContext* imm);
// S2.2: InstallD3DHooks hooked DrawIndexedInstanced and DrawInstanced; their detours also call srcb::OnDraw and the SR
// probe, so sr_cb does not hook them again (a second hook on a function fails).
bool InstancedDrawHooks();
bool On();  // installed and not stopped (cheap)
bool Instanced();  // the second view by doubled instances, not NVIDIA's Multi-View Rendering (any thread)
// Render thread: a game shader on the slots MVR binds drew in an MVR pass (refused by the patch: it declares VS or PS
// constant buffer 3 or a PS texture slot of the extra view); MVR stays off for the session, with one WARNING.
bool SlotOff();

// Render thread, every frame start before the shot is prepared: `enabled` = the setting and the hotkey. Reports the
// shot comparison of the previous frame.
void OnFrameStart(bool enabled);
// A shot starts in this frame: the comparison's image names go to names[base..], its pairs to pairs[0..]. Returns the
// number of images (0: none in this shot, the reason is logged); *pairCount gets the number of pairs.
int PrepareShot(const char** names, int base, int max, shots::Pair* pairs, int maxPairs, int* pairCount);
void CancelShot();  // the shot did not start: the comparison is dropped without a log line
// Outer L's (eye 0) and outer R's (eye 1) CBeginEye: the eye's focus window in this frame as a map from outer's clip
// space, focus = (sx x + ox w, sy y + oy w, z, w). valid = false: no focus projection in this frame. w x h: outer's
// target size (the game's render size; 0: not checked).
void SetWindow(int eye, bool valid, double sx, double ox, double sy, double oy, uint32_t w, uint32_t h);
// The near plane of the engine's projection in metres (depth = 1 - near / z), for [debug] mvr_depth_mm; 0: not known.
void SetNearPlane(float metres);
// mvr_motion's window source (docs/mvr.md B10): the eye's SetWindow map of this frame and of the last frame (cur when
// the last frame had none), {sx, ox, sy, oy}; fromOuter: the focus group of the eye skipped its own forward pass in this
// frame (B9d). False: no valid window in this frame.
bool MotionWindows(int eye, double cur[4], double prev[4], bool* fromOuter);
// Focus L's (eye 0) and focus R's (eye 1) CBeginEye: whether the group renders the focus window.
void FocusGroup(int eye, bool projected);
// Skip (default): the focus groups skip their G-buffer pass and get the stash, its depth made conservative
// ([debug] mvr_depth_dilate, mvr_depth_slope, mvr_depth_bias). Diagnosis modes (hotkey cycles): SkipRaw the same with
// the depth as MVR drew it (it flickers); the others run focus's own pass and then: NoDepth the stash without its depth,
// OuterOnly nothing, Overwrite the whole stash (tests).
enum class Mode { Skip, SkipRaw, NoDepth, OuterOnly, Overwrite };
void SetMode(Mode m);
Mode GetMode();
const char* ModeName(Mode m);

// The executor thunk (quad's RunTask) before the engine's Execute of every task. group: the task's eye group
// (0 outer L, 1 outer R, 2 focus L, 3 focus R, -1 none). True: do not execute it, call its Finish instead.
bool BeforeTask(uint8_t* task, int group);
void AfterTask(uint8_t* task);  // after the engine's Execute (not after a skipped one)

// MVR forward, step 1 (docs/mvr.md B9a), [debug] mvr_early: focus L's SSAO and lights (mode 2: SSAO only) run in
// outer L's group, right
// before its CPhase3Render (the forward pass that a later step draws with MVR), and the focus group skips them. Only
// focus L: the focus clones are shared, and outer R's group (which would run focus R's) comes before focus L's group.
// With mvr_forward (step 3, below) focus R's run in outer R's group as well, into focus R's own clones.
// B20 K3: focus L's run also in the corner layout and with DLSS SR's scene sets (focus's targets: its clones, its scene
// clones or the engine's textures, as the focus group's swap puts them in). B20 K4: focus R's too, into the twins of
// those targets (refused at the game's size without the identity focus set, SetSizes).
// The run order of quad's RunTask:
//   EarlyWanted(eye) -> quad swaps focus's view in and puts focus's clones in -> EarlyBegin(eye, projected) -> the
//   engine's CBeginEye, CSSAORender, CPhase2Render of the focus group without their Finish -> clones out, view back,
//   outer's CBeginEye again without its Finish -> EarlyEnd(eye, ...).
enum class Kind { Other, Phase1, Build, Ssao, Phase2, Phase3 };
Kind KindOf(uint8_t* task);  // by vtable; Other when not installed
void SetEarly(int mode);     // the setting and its hotkey: 0 off, 1 SSAO and lights, 2 SSAO only, 3-5 diagnosis
constexpr int kEarlyModes = 6;
int GetEarly();
const char* EarlyName(int mode);
// True when this frame's eye should get its focus's SSAO and lights now (setting, B8 on and in skip mode, outer's
// stash from this frame, no shot). Counts the reason when not.
bool EarlyWanted(int eye);
// After the swap, with focus's clones in: the focus group's choice is made now (skip its G-buffer pass, SSAO and
// lights) and the stash goes into the clones. False: not now (the reason is counted); the focus group decides at its
// own time as in B8.
bool EarlyBegin(int eye, bool projected);
void EarlyRefused(int eye, const char* why);  // quad could not swap (the reason is counted)
void EarlyEnd(int eye, double ms, bool ok);   // ok = false: an engine fault in the early tasks
void EarlyWaited(double ms);                  // time quad waited for the engine's recording workers before the swap
// MVR forward, step 2 (docs/mvr.md B9c), [debug] mvr_forward_test with mvr_early=1 and the PS patch (mvr_ps.h): a shot
// frame also runs outer L's forward pass (CPhase3Render, right after the early run) with MVR. Its targets go to the
// two-slice copies as in the G-buffer pass, each filled at its first bind or clear: slice 0 with the game's texture,
// the corner of slice 1 with focus's clone (focus L's G-buffer, SSAO and lights from the early run). Before each draw
// the module picks 2 views when the VS is patched and the PS is patched or needs no patch, else 1; a patched PS gets
// PS slot 3 (view 1's screen input map, the UV scale, the magic value) and the views of its screen textures on focus's
// clones in t21..t25. After the pass slice 0 goes back to the game's targets and the corners are kept; focus L's own
// CPhase3Render then runs as always and the shot compares its targets with them (images mvr_f<k>_focus and _ours, log
// lines "MVR forward test shot"). Nothing goes into focus's clones: the frame shows focus's own forward pass.
// A bind of targets of another size (the game's 1/2 size f9 and its depth) pauses MVR: one view into the game's
// targets until the next bind with an outer-size target; their clears go to the game's views too.
// MVR forward, step 3 (docs/mvr.md B9d), [debug] mvr_forward (live, hotkey mvr_modifier + mvr_forward_key; needs
// mvr_early=1, the PS patch and B8 in skip mode): every frame outer L's and outer R's CPhase3Render run with MVR right
// after their eye's early run (focus R's SSAO and lights then run early in outer R's group too). At the end of the pass
// view 1's corners go into focus's clones (colors by copy, the depth by mvr_forward_depth, below), the
// pass's clears of targets of other sizes (the 1/2 size f9) are repeated on their focus clones, and the focus group
// skips its CPhase3BuildCommandThread and CPhase3Render (Finish only). A pass with draws that miss view 1 (one view, or
// into targets of other sizes) leaves the clones alone and the focus group runs its own.
// The focus clones are shared by both eyes, and outer R's group comes before focus L's: each clone that the early runs
// and the forward passes write (noted as they are bound, cleared or filled) gets focus R's own copy from the clones
// module (clones::WantTwin, made at the next frame start), which focus R's work then uses (clones::SetFocusEye). Focus
// R's early run (and with it its live pass) waits until every noted clone has one.
// B20 K4: in the corner layout (outer smaller) the pass binds outer's clones; their copies are at the slices' size,
// slice 0 gets outer's clone in its top-left corner (the depth by a pass), view 0 draws there through its gated
// transform, and a pause at targets of another size keeps the game's viewports. Focus's targets are its clones, its
// scene clones with DLSS SR or, at the game's size, the engine's textures (focus R's: their twins).
void SetForward(bool on);
bool GetForward();
// The depth the live pass leaves in focus's clone ([debug] mvr_forward_depth): 0 as MVR drew it, 1 plus mvr_depth_bias
// float steps, 2 conservative like the G-buffer stash, 3 (default) as drawn, and while the focus group's velocity pass
// draws (an R16G16 target with the depth clone bound) a conservative copy (dilate, slope, bias) in its place; in the
// corner layout (B20) outer's velocity pass gets the same for outer's forward depth ([debug] mvr_outer_vel_cons, on by
// default; without it the night artefacts of 2026-11-17: wrong motion on outer's cockpit for DLSS and B10). 1 and 2
// thin out the crowd in the stands (a later pass tests the crowd against this depth); with 0 focus's own geometry in
// the velocity pass misses the nearer MVR depth and the cockpit smears after DLAA while driving (docs/mvr.md B9d runs 3,
// 4).
constexpr int kForwardDepthModes = 4;
void SetForwardDepth(int mode);
int GetForwardDepth();
const char* ForwardDepthName(int mode);
// B12 (docs/mvr.md), [debug] mvr_ms_color_skip (live, hotkey mvr_modifier + mvr_ms_color_skip_key, default on): in the
// live forward pass a multisampled color target gets no copy of focus's color into slice 1 when the pass cleared its
// depth first (a multisampled forward pass then shades its color from scratch; AMS2 draws the opaque sky dome first).
void SetMsColorSkip(bool on);
bool GetMsColorSkip();
// [debug] mvr_gbuffer_with_forward (restart only, default on): a focus group takes outer's G-buffer (and the early SSAO
// and lights) only in frames whose forward pass also comes from outer. When outer's live forward pass of the eye was
// refused or failed (or the live forward is off), the focus group's first G-buffer task takes back the skip and the
// group draws its whole image itself: its own forward geometry over outer's G-buffer shows the cockpit twice under
// DLAA or the game's TAA far from the track's origin (float rounding moves the two up to about a millimetre apart).
// [debug] mvr_forward_other (restart only, default on): the live forward pass draws into targets of another size than
// outer's (AMS2: the 1/2 size clouds) with two views when they are single-sample 2D
// textures whose focus clones are the same fraction of focus's size and the PS reads no screen inputs: two-slice
// copies like the pass's own targets, view 1's rows scaled to the clones' corner of slice 1, which goes into the clones
// at the pass's end. Off (or a target that does not qualify): MVR pauses there and the focus group draws its own pass.
// B12 step 5 (docs/mvr.md), [debug] mvr_ms_slices (restart only, default on): the multisampled forward targets become
// three-slice arrays (clones::WantArray with 3), whose slices 1 and 2 are focus L's and focus R's clones of them
// (clones.h). Outer L's live pass draws view 1 into slice 1, outer R's into slice 2 (renderTargetIndexOffset), each
// clears only slice 0 and its own slice, and neither copies anything into or out of the slice: focus's group reads it
// there.
// B20 K5, the corner layout with MSAA (outer's multisampled forward targets are its own clones): their engine textures
// become three-slice arrays at the game's size whose slice 0 is outer's clone too (clones::WantArray with outerSlice:
// outer's views like the engine's, its sizes outer's, the corner at the top left), slices 1 and 2 focus's as above.
// Until they are made the pass refuses (D3D11 copies no part of a multisampled texture); then it runs like B12 step 5
// with view 0 in the corner of slice 0 (B20 K2) and copies nothing.
// B20 K5b (docs/mvr.md), [debug] mvr_gbuffer_slices (restart only, default on): in the corner layout without DLSS SR
// (focus at the game's size) the G-buffer pass's colors ask for their engine textures as three-slice arrays at the
// game's size (clones::WantArray: focus L's clone slice 1, focus R's twin slice 2, the engine's views slice 0; outer's
// clone stays a texture of its own). The pass then draws into the array: view 0 into slice 0's corner (copied back into
// outer's clone as before), view 1 straight into focus's slice (no extract copy, counted "read in their slice"; a shot
// frame, a diagnosis mode or focus R before its twin go through the stash, and Fill copies it into focus's slice). The
// corner layout's other copies (the G-buffer's depth: focus gets it conservative; the forward pass's, bound with that
// depth) get three slices, so outer R's G-buffer pass draws view 1 into slice 2 of all its targets; each clear of a
// slice array covers slice 0 and the eye's slice only.
// B11 (docs/mvr.md), [debug] mvr_velocity_skip (live, hotkey mvr_modifier + mvr_velocity_skip_key), mode 3 only: at the
// first draw of the focus group's velocity pass (the bind above) the fill source writes the focus view's motion vectors
// from outer (mvr_motion, B10) into the pass's target, and the pass's draws are skipped (the engine's object loop
// stays, its draw calls go). The camera motion pass at its start reads the linear depth: the fill gets it from the PS
// shader resources of that draw (R32 at the target's size). When the source refuses (shot frame, DLAA off, the forward
// not from outer, ...) the pass draws as before.
// `slice`: the linear depth's slice (B20 K5b: a G-buffer color as focus's slice of the engine's three-slice array).
using VelocityFillFn = bool (*)(ID3D11DeviceContext* c, int eye, ID3D11Texture2D* depth, UINT slice,
                                ID3D11Texture2D* target, const char** why);
void SetVelocityFill(VelocityFillFn fn);
void SetVelocitySkip(bool on);
// B11: focus eye `eye`'s velocity pass got outer's vectors (and dropped its draws) in this frame, or in the previous
// one (`previous`, for a decision before this frame's pass ran).
bool VelocityFilled(int eye, bool previous);
// B11: why the velocity passes of this frame will draw their own vectors whatever the fill source says (the settings as
// they are now: mvr_velocity_skip off, no fill source, a forward depth mode other than 3); null when the fill can run.
// The settings change at the frame start, so a decision before this frame's pass sees the frame's state.
const char* VelocityFillWhy();
bool GetVelocitySkip();
// From every draw detour before the real draw: true = drop the draw (a velocity pass whose target got the vectors).
bool SkipDraw(ID3D11DeviceContext* c);
// B13 (docs/mvr.md), [debug] mvr_gbuffer_ps (live, hotkey mvr_modifier + mvr_gbuffer_ps_key): in the G-buffer pass a
// draw with two views and a patched PS gets PS slot 3 (view 1's rows with the magic value) and in t26 outer's live track
// map read in the focus window, as in the forward pass. The track's G-buffer shaders read that map (wetness, roughness)
// at their screen UV; without it view 1 reads outer's map at another place. A patched PS that also reads globalTexture0..4
// (none in the capture's G-buffer pass) keeps the game's slot 3 and draws view 1 as before.
void SetGbufferPs(bool on);
// O1 ([debug] mvr_bind_skip, live): an MVR draw binds its t21..t26 (forward) or t26 (G-buffer) only when the views
// differ from its pass's latest bind or a PS bind reached those slots since.
void SetBindSkip(bool on);
bool GetBindSkip();
// O1 step 3 ([debug] mvr_state_track, live): where an MVR draw takes its PS state (the shader, PS slot 3, the views at
// its screen texture slots). 0 = PS*Get* at every draw; 1 = the hooks' state (sun_fx PSSetShader, clones
// PSSetShaderResources, this module's PSSetConstantBuffers(1)), valid from each pass's begin; 2 = as 1, checked against
// PS*Get* (mismatches in the stats line).
constexpr int kStateTrackModes = 3;
void SetStateTrack(int mode);
int GetStateTrack();
bool GetGbufferPs();
// B15 (docs/mvr.md), [debug] mvr_direct_extract (live, hotkey mvr_modifier + mvr_direct_extract_key): at the end of the
// G-buffer pass the corners of slice 1 go straight into focus's clones instead of into the eye's stash (one copy less
// per target and eye). Eye L always; eye R only into focus R's twins, the rest through the stash. Not in a shot frame or
// a diagnosis mode.
void SetDirectExtract(bool on);
bool GetDirectExtract();
// B17 (docs/mvr.md), [debug] mvr_native_targets (live, hotkey mvr_modifier + mvr_native_key): the G-buffer pass's
// outer-size targets become the game's own two-slice arrays (clones::WantArray, made at the next frame start); a target
// that is one is its own copy, so slice 0 is neither copied in nor back (the forward pass's depth too). Off: such a
// target gets a copy like before (the copies' cost in an A/B); arrays already made stay.
void SetNativeTargets(bool on);
bool GetNativeTargets();
// Quad: the vtable of the focus groups' CPhase3BuildCommandThread (found by class name; 0: none).
void SetPhase3BuildVtable(uintptr_t vt);
// B19 (docs/mvr.md), [debug] mvr_livetrack_skip (live, hotkey mvr_modifier + mvr_livetrack_skip_key): a focus group
// skips CLiveTrackBuildCommandThread and CLiveTrackRender (its own live track map: rubber, dirt and skid marks at the
// eye's size) when its G-buffer, SSAO, lights and forward all come from outer's passes in this frame: their shaders
// read outer's map in the focus window (B9d, B13), so focus's own goes unread. The render replays what the build
// recorded, so it is skipped whenever the build was. Not in a shot or task map frame. Until the group's CEndEye every
// draw is checked: one whose pixel shader reads the map (mvrps::Info::liveTrack) stops the skip for the session (log
// line; the setting or the hotkey turned on again resumes it). Quad gives the vtables (by class name; 0: none).
void SetLiveTrackVtables(uintptr_t render, uintptr_t build);
void SetLiveTrackSkip(bool on);
bool GetLiveTrackSkip();
// [debug] mvr_livetrack_early (live): focus's own live track map for view 1 of outer's G-buffer and forward passes, in
// place of outer's map read in the focus window (with DLSS SR at outer's render size, its thin parts stretched into
// blocks). Quad's RunTask, right before outer's CPhase1Render of the eye: EarlyMapWanted(eye) -> quad swaps focus's
// view and targets in as for the early SSAO and lights -> focus's CBeginEye, the recording of its
// CLiveTrackBuildCommandThread (without the release of its dependents) and its CLiveTrackRender (the replay) run
// without their Finish -> outer's back -> EarlyMapEnd(eye, ...). View 1 then reads a view of focus's target (else
// outer's window); the focus group skips both tasks.
// [debug] mvr_livetrack_mvr (live, with mvr_livetrack_early): outer's own CLiveTrackRender draws focus's map too, as
// view 1 of MVR (a forward-like pass: its targets on two-slice copies, view 1 at the size of focus's map: the whole
// slice 1 with the map at the game's size, clones_lt_full, else the corner at focus's view size; each copy filled at its
// first bind unless cleared); at its end view 1's part of the colors goes into focus's map (where the early run draws),
// and EarlyMapWanted skips the eye's early run. With the map at the game's size its targets become the game's
// three-slice arrays at the next frame start (mvr_native_targets): focus's clones are slices 1 and 2 (focus R's twin),
// view 1 draws into them and nothing is copied in, back or into focus's map. Not with DLSS SR or outer
// in its own clones (outer's map smaller than focus's view: the early run draws it), nor when a draw misses view 1.
// 2 (diagnosis): the pass writes scratch textures instead of focus's clones, the early run draws focus's map as before,
// and every 5 s a shot (x64\qvfr\shots) holds both maps of each eye and colour target with their pixel differences.
void SetLiveTrackMvr(int mode);
int GetLiveTrackMvr();
const char* LiveTrackMvrName(int mode);
bool EarlyMapWanted(int eye);                    // true: run it now (else the reason is counted)
void EarlyMapRefused(int eye, const char* why);  // quad could not run it (the reason is counted)
void EarlyMapEnd(int eye, double ms, bool ok);   // ok = false: an engine fault in the moved tasks
// Diagnosis for benchmarks (sequence switch mvr_outer_r_skip): outer R skips the recording and the rendering of its
// G-buffer and forward passes, and the rest of the frame runs as after them. The right eye's picture is wrong meanwhile.
void SetOuterRSkip(bool on);
bool GetOuterRSkip();
// The four views, [debug] mvr_four_views (live, default off; sequence switch of the same name): outer L's CLiveTrackRender
// and CPhase1Render draw outer R and focus R too, by instancing on any card (four_views.h, mvr_eyes.h). Outer R's group then
// skips the recording and the rendering of both (CLiveTrackBuildCommandThread, CPhase1BuildCommandThread) and gets its
// images in the place of CPhase1Render; focus R gets outer's as with outer R's own pass. CPhase3Render stays per eye.
// - Copies: arrays of four slices (outer L, focus L, outer R, focus R), the game's own ones (clones::WantFourSlices) or, in
//   the corner layout and without mvr_native_targets, the module's.
// - The live track pass draws all four maps; where focus's maps are not made from outer's pass (DLSS SR, outer in its own
//   clones) the two outers', and focus R's early run (EarlyMap) moves into outer L's group (FourMapOfR).
// - The tail (the sun's masks) goes into copies for both outers. A draw that takes the sun's place on the screen goes out
//   once per eye.
// - First the passes are watched, drawn the old way, until their shaders and arrays are ready and the camera check is good.
//   A draw the patch cannot take, a missing piece or a fault ends the four views inside the pass: the rest of it goes the
//   old way in the same copies, outer R draws its own passes in the same frame, and the log says why. They start again
//   after a pause that grows from stop to stop; only an exception keeps them off until the setting goes on again.
// - Mode 2 draws every frame the old way, watches both passes with the same conditions and counts all obstacles and the frames
//   without any. Its checks cost CPU time.
// - Mode 3: outer L's CPhase3Render draws every view too, and outer R's group skips CSSAORender, CPhase2Render,
//   CPhase3BuildCommandThread and CPhase3Render. The forward pass reads SSAO and the lights, so focus R's and outer R's run
//   in outer L's group before it, outer R's on its own copies of the targets both outers share (clones::WantRight). Its
//   group then runs on these copies (SetRight), so its G-buffer and depth need no copy. A stop in the forward pass costs
//   only that pass: outer R's images go into the shared targets and its group draws its own forward pass, as in mode 1.
// - Mode 4 watches all three passes, as mode 2.
constexpr int kFourModes = 5;
void SetFourViews(int mode);  // 0 off, 1 the G-buffer, 2 it only watched, 3 the forward pass too, 4 both only watched
int GetFourViews();
// [debug] mvr_four_mvr (live, default on; sequence switch of the same name): where the card has NVIDIA Multi-View Rendering,
// the draws with four views go out with an instance per eye, and it makes the focus of each eye, as without the four views:
// the vertex shaders run once per eye instead of once per view. Only the way of drawing differs: same slices, same images but
// for the rounding at edges. Four instances draw them, without a stop:
// - off, without Multi-View Rendering ([mvr] mode, the card);
// - for whole frames, as the two ways round a position differently: while a shader of the way by MVR is being made, and for
//   kPairPause frames after a draw whose shader cannot have one (this draw alone in its own frame);
// - after the driver refused to switch the views, until the setting goes on again;
// - a texture laid over the targets, one draw without a depth test.
// In the corner layout (outer smaller than the game's size) one viewport of the slices' size serves both views, and outer goes
// into its corner by a matrix, as in the passes without the four views.
void SetFourPairs(bool on);
bool GetFourPairs();
// Quad, before outer L's CPhase3Render, after focus L's early SSAO and lights: focus R's and outer R's run there now.
bool FourLightsWanted();
// Quad, around the engine's CBeginEye, CSSAORender and CPhase2Render of outer R in outer L's group. False: not now.
bool RightLightsBegin();
void RightLightsEnd(double ms, bool ok);  // ok = false: an engine fault
void RightLightsRefused(const char* why);  // quad could not run them (static text)
// Quad, outer R's CBeginEye after its clones went in, and its CEndEye before they go out: the group runs on outer R's own
// copies when outer L's forward pass drew outer R in this frame.
void OuterRBegin();
void OuterREnd();
bool FourViewsWanted();  // quad, at outer L's CBeginEye: this frame's eyes are asked for (fourviews::SetEyes)
bool FourMapOfR();       // quad, before outer L's CPhase1Render: focus R's early live track map runs there too
void SetLiveTrackEarly(bool on);
bool GetLiveTrackEarly();
// Why focus eye `eye` (0 L, 1 R) draws its own G-buffer, SSAO, lights or forward in this frame; null when all of them
// come from outer's passes (decided once the group's CPhase1Render ran or was skipped). Not in a shot or task map frame.
const char* FromOuterWhy(int eye);
// The focus group of `eye` has outer's sun masks (read in its window) in this frame instead of its own.
bool SunMasksFromOuter(int eye);
// O3 (docs/mvr_optimizations.md): outer's CForwardRender draws focus's transparent objects as view 1 of MVR. Its MVR
// part runs from the task's first bind of the eye's CPhase3Render color and depth (the live forward pass's, B9d) to the
// next bind of other targets, and slice 1 goes into focus's clones at the task's end; the velocity pass, the TAA resolve
// and the low-resolution targets draw as the game's. The focus group then records its forward with an empty draw queue
// and without focus culling (quad). It needs the live forward pass of the eye in the same frame and DLSS in place of
// the game's TAA (the game's TAA reads a mask of the objects that view 1 does not draw). [debug]
// mvr_forward_transparent (live): 0 off, 1 on (the copies in at its start and the depth back and out always), 2 on and
// the copies as CPhase3Render's pass left them when nothing wrote them since, the depth not back or out when its objects
// wrote none.
void SetForwardRenderVtable(uintptr_t vt);  // quad: CForwardRender's, by class name
void SetPostForwardVtable(uintptr_t vt);   // quad: CPostForwardBlurRender's, for the count of its draws
void SetForwardTransparent(int mode);
int GetForwardTransparent();
// [debug] mvr_forward_transparent_late (live): the focus group's queue keeps the objects the game draws after the
// velocity pass, at full size and into the low-resolution target (quad, late_queue.h): outer's MVR part does not draw
// them. Frames with low-resolution objects then stay with O3. Off: such a frame goes to the focus group.
void SetForwardTransparentLate(bool on);
bool GetForwardTransparentLate();
// quad, every frame start: why DLSS does not stand in for the game's TAA now (null: it does).
void SetTransparentDlssWhy(const char* why);
// Focus group (quad): null when outer's CForwardRender put the eye's transparent objects into focus's clones in this
// frame, else why not.
const char* TransparentFromOuterWhy(int eye);
// quad: the focus group's queue was emptied (`kept`: but for its late objects, `low` of them low-resolution), or its
// culling skipped, for O3 (counted in the stats line).
void TransparentFocus(int eye, bool emptied, bool cullSkipped, unsigned kept = 0, unsigned low = 0);
// clones (CopySubresourceRegion, CopyResource, ResolveSubresource; UINT_MAX: all subresources): a write O3 mode 2 needs
// to see.
void NoteCopy(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT subresource);
void SetTaskMapFrame(bool on);  // quad: a task map frame (mvr_map_key) lists every task, the map's too
void EyeGroupEnd();             // quad: an eye group's CEndEye, before the engine's
// A focus group's CBeginEye, after its clones went in (the eye of the velocity pass's depth, above).
void FocusGroupIn(int eye);
// Task map of a shot frame or of a map frame (render thread): every task of the eye groups with its draws, binds,
// clears and the distinct targets it bound, one log line per task that touched the immediate context; `detail` adds
// the distinct PS shader resources and constant buffers of its draws (resource ids, clones marked).
void TaskMapBegin(const char* group, const char* name, bool detail);
void TaskMapEnd();
// S1 probe (docs/dlaa-plan.md S1: when the scene phase ends and the phase after TAA starts). In a task map frame each
// mapped task also gets a line "MVR task map S1" when it saw any of: the TAA resolve and locks recordings (begin and
// end, with the task's draw count at that moment, so draws inside the recording show), the TAA resolve's D3D11 draw
// (its targets' ids and the engine's caller), draws into that draw's color source afterwards (the scene color the
// windscreen, particles and sharpening draw into, with their depth target), the distinct viewports set and their
// callers, and the engine's size constants (device+0x9b18 per context, postprocess+0x100) when they changed.
bool TaskMapOn();     // render thread: a task is mapped now
bool TaskMapFrame();  // any thread: this frame is a task map frame (callers skip building event texts otherwise)
// Any thread: an event of the mapped task when it comes on its thread, else (in a map frame) a log line of its own.
void TaskMapEvent(const char* text);
// A DrawIndexed(6) on the immediate context (before the draw, even when DLSS replaces it): the TAA resolve is noted.
void TaskMapDraw6(ID3D11DeviceContext* c, void* caller);
void TaskMapViewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* vps, void* caller);

// D3D11 detours of the immediate context, before the real call (after the clones' mapping): the targets to bind or
// clear instead during the MVR part. MapTargets: false = bind as they are; rtvOut has room for n entries.
bool MapTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
                ID3D11RenderTargetView** rtvOut, ID3D11DepthStencilView** dsvOut);
// The clear's values: the live forward pass repeats its clears of other-size targets on their focus clones.
ID3D11RenderTargetView* MapClear(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]);
ID3D11DepthStencilView* MapClear(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT flags, FLOAT depth,
                                 UINT8 stencil);
// A draw's kind and arguments: outer's live track pass draws its last draw (the one reading its own target) once more
// for focus.
struct DrawCall {
    enum Kind { None, Draw, DrawIndexed, DrawInstanced, DrawIndexedInstanced } kind = None;
    UINT count = 0, start = 0, instances = 1, startInstance = 0;
    INT base = 0;
};
// Draw detours, before the real draw: true = call AfterDraw after it (draw counts in a shot frame only).
bool BeforeDraw(ID3D11DeviceContext* c, const DrawCall* call = nullptr);
void AfterDraw(ID3D11DeviceContext* c);
// Draw detours, in place of the real Draw or DrawIndexed: true = drawn here with both views' instances.
bool DrawViews(ID3D11DeviceContext* c, bool indexed, UINT count, UINT start, INT base);

// The displays' second draw (display_redraw.h), render thread. SecondViewNow: the draw about to go out is one of outer's
// live forward pass that draws the eye's focus too; `slice`: view 1's array slice, fw x fh: focus's render size (view 1
// lies in the top-left corner of that size), jitter: the engine's projection offset. False: it is not (`why` set when the
// draw should have been one).
struct SecondView {
    int eye = 0;
    UINT slice = 0, fw = 0, fh = 0;
    float jitter[2] = {};
    bool jitterKnown = false, instanced = false;
    // The four views: focus's view number. The draw has a viewport for each of the four, `slice` is of the bound targets, and
    // OneViewIntoSlice1 sends this view alone into slice 1 of targets of the caller's.
    int view = 0;
};
int SecondViews();  // 2: the draw has the focus of both eyes (the four views), k = 0 focus L's and 1 focus R's
bool SecondViewNow(ID3D11DeviceContext* c, int k, SecondView& out, const char** why);
void OneViewIntoSlice1(ID3D11DeviceContext* c, int view);  // -1: every view into its own slice again
bool InLiveForward();  // cheap: outer's live forward pass runs on this thread
// Multi-View Rendering's view count around the module's own work inside such a draw (nothing by instancing), with OwnCalls:
// off, a full-screen draw covers the bound slice.
void SetTwoViews(ID3D11DeviceContext* c, bool on);
// While one is alive, this thread's D3D11 calls pass the module's hooks unseen (as clones::RawScope for the clones').
// OwnCalls or this module's own D3D11 calls run now on this thread: the state hooks leave what they know of the game's state
// as it is (own work puts back what was bound), and own draws go straight out.
bool OwnWork();
void OneViewNow(ID3D11DeviceContext* c);  // before an own draw: Multi-View Rendering that a draw with four views left on goes off
// While the draws have four views the bound shader may be the patched one: the game's shader behind it, else `ps` itself. For a
// shader read back from the context or set again after such a read.
ID3D11PixelShader* GamePs(ID3D11PixelShader* ps);
class OwnCalls {
public:
    OwnCalls();
    ~OwnCalls();
    OwnCalls(const OwnCalls&) = delete;
    OwnCalls& operator=(const OwnCalls&) = delete;

private:
    bool prev_;
};

std::string Describe();      // one part of the summary line
void LogStats(bool totals);  // a stats line per interval, the session totals at the end
void Shutdown();             // VR_Shutdown: textures released

// qvfr_proxy_smoke --mvr-pass: fake tasks and fake clones on a test device (no shot images).
using CloneFn = ID3D11Texture2D* (*)(ID3D11Resource* original);
// B17 in the smoke: stand-ins for clones::IsArray and clones::WantArray (null: the clones module).
using NativeFn = bool (*)(ID3D11Resource* res);
using WantArrayFn = void (*)(ID3D11Resource* res, UINT slices, bool outerSlice);
// B12 step 5: stand-in for clones::FocusSlice (null: no slice clones).
using SliceFn = int (*)(ID3D11Resource* original, int eye, uint32_t* w, uint32_t* h);
// B20 K5: stand-in for clones::OuterSlice (null: no outer slice clones).
using OuterSliceFn = bool (*)(ID3D11Resource* res, uint32_t* w, uint32_t* h);
void TestNative(NativeFn isArray, WantArrayFn want, SliceFn slice = nullptr, OuterSliceFn outerSlice = nullptr);
// B20 K5b with DLSS SR: stand-in for clones::WantSceneSlices (null: the clones module).
using WantSceneFn = void (*)(ID3D11Resource* original);
void TestSceneSlices(WantSceneFn want);
// The stand-ins for focus's clones at its view size: clones::FocusSlice of them, and whether focus R has its own (asked for if
// not). Null: as the others, always. The next frame finds all clones made again.
void TestViewClones(SliceFn slice, NativeFn twin);
// B20 K2 in the smoke: stand-in for clones::Original (outer's fake clones to the game's targets; null: none).
using OriginalFn = ID3D11Resource* (*)(ID3D11Resource* res);
void TestOriginal(OriginalFn fn);
void TestSetup(ID3D11DeviceContext* ctx, const void* phase1Vtable, const void* buildVtable, CloneFn clone,
               JitterFn jitter);
struct TestState {
    unsigned passes = 0, focusSkipped = 0, fills = 0, binds = 0, clears = 0, mapFailures = 0, patchedSets = 0;
    unsigned plainSets = 0, cbRebinds = 0, copiedBack = 0, stashed = 0, masks = 0, viewsFailures = 0, failures = 0;
    bool stashValid = false, jitterKnown = false, faulted = false, lateStart = false;
    float rows[2][4] = {};  // M's x and y rows of the last pass
    // B13, the last pass: draws of patched PS with view 1's rows, kept as before, the live track map read, misses.
    unsigned gbufPsDraws = 0, gbufPsKept = 0, srvMisses = 0;
    bool liveTrack = false;
    unsigned direct = 0;  // B15: targets written straight into focus's clones (in the frame)
    unsigned sliceDirect = 0;  // B20 K5b: of them, colors focus reads in their slice (nothing written)
    unsigned native = 0;  // B17: the last pass's targets that were the game's own arrays
    bool corner = false;  // B20 K2: the last pass ran in the corner layout (its slices sw x sh)
    bool sr = false;      // S2.2: ... at DLSS SR's render sizes (SetSceneSizes, SetSrActive)
    unsigned oddViewports = 0;
    bool inst = false;        // by instancing
    unsigned viewDraws = 0, twinDraws = 0;  // ... the last pass's draws with doubled instances, with a doubled layout
    uint32_t sw = 0, sh = 0;
    const char* earlyWhy = nullptr;  // B20 K3: the latest reason an early run did not go (static text)
};
TestState TestGet();
// B11 in the smoke: the linear depth B11 finds among the bound PS shader resources for a w x h target (null: none) and
// its slice.
ID3D11Texture2D* TestLinearDepth(ID3D11DeviceContext* c, UINT w, UINT h, UINT* slice);
ID3D11Texture2D* TestArray(int k);
// Overrides mvr_depth_bias, mvr_depth_slope and mvr_depth_dilate (steps < 0: the settings).
void TestDepthBias(int steps, float slope, bool dilate);  // the two-slice copy of target k (not referenced), null when none
void TestEnd();                     // the next frame start (counters of the frame reset)
// qvfr_proxy_smoke --mvr-pass: SlotOff, the draws counted with shaders on MVR's slots, and back to none.
bool TestSlotOff();
uint64_t TestSlotDraws();
void TestSlotReset();
// The pass's switch of the number of views, outside a pass.
bool TestViews(ID3D11DeviceContext* ctx, uint32_t views);
// qvfr_proxy_smoke --mvr-forward: after OnFrameStart and SetWindow, arms the forward test of this frame without shot
// images, as if focus L's SSAO and lights had run early; `phase3Vtable` stands for CPhase3Render's.
void TestForward(const void* phase3Vtable);
struct TestForwardState {
    bool outerDone = false, focusDone = false, failed = false;
    std::string why;  // the pass's failure or why it did not run
    unsigned draws = 0, plainDraws = 0, psPatchedDraws = 0, psCbRebinds = 0, srvMisses = 0, copyIns = 0;
    unsigned binds = 0, mapFailures = 0, viewsFailures = 0, copiedBack = 0;
    unsigned pauses = 0, pausedDraws = 0, pausedClears = 0;  // binds of other sizes (MVR paused)
    int stashed = 0;
};
TestForwardState TestForwardGet();
ID3D11Texture2D* TestForwardStash(int k);  // the corner of slice 1 of forward target k (not referenced)
// qvfr_proxy_smoke --mvr-forward, live mode (B9d): after OnFrameStart and SetWindow, the live forward pass of eye L as
// if focus L's early run had gone (focus L decided to skip, its SSAO and lights done).
void TestForwardLive(const void* phase3Vtable);
// As if outer R's G-buffer and forward passes of this frame went well. Returns the frames skipped since
// SetOuterRSkip(true).
uint64_t TestOuterRPasses();
// As if the eye's early run began now.
void TestEarlyMark(int eye);
// B20 K3 in the smoke --mvr-pass: stand-ins for CSSAORender's, CPhase2Render's and CPhase3Render's vtables and
// mvr_early = 1, so quad's calls of the early run (EarlyWanted, EarlyBegin, EarlyEnd) can be made by hand; null: off.
void TestEarly(const void* ssaoVtable, const void* phase2Vtable, const void* phase3Vtable);
struct TestLiveState {
    unsigned passes = 0, ok = 0, focusSkipped = 0, buildSkipped = 0, otherClears = 0, otherClearMisses = 0;
    unsigned twinEntries = 0, velBinds = 0;  // focus clones noted for focus R's twins
    unsigned velFilled = 0, velSkippedDraws = 0, velDrawn = 0;  // B11
    unsigned native = 0, copiedBack = 0;  // B17: the last live pass's targets that were the game's arrays, copied back
    // B12, the last live pass: targets copied in from focus's clones, cleared first (no copy-in), multisampled.
    unsigned copyIns = 0, clearFills = 0, msTargets = 0, colorSkips = 0;  // colorSkips: mvr_ms_color_skip
    unsigned sliceTargets = 0, sliceClears = 0;  // B12 step 5, the last live pass: targets read in their slice, clears
    unsigned focusDepthClears = 0;  // fallback clears of the focus MSAA depth slice
    // The last live pass: draws into targets of another size with two views, those targets put into focus's clones.
    unsigned otherDraws = 0, otherTargets = 0;
    unsigned composites = 0;  // the last live pass: draws that lay a target of the pass over another (CompositeDraw)
    std::string why;  // the latest live pass's failure
    unsigned faults = 0;    // the session's faults at the end of the live pass (MVR stays on)
    bool faultOff = false;  // the live pass off after them
    bool on = false;        // MVR on (On())
    unsigned transparentPasses = 0, transparentOk = 0;  // O3: outer's CForwardRender passes, those into focus's clones
    // O3 mode 2, the last pass: copy-ins skipped (CPhase3Render's copies kept), the depth's copies back and into
    // focus's clone skipped, a draw or clear of its MVR part wrote depth or stencil.
    unsigned transparentKept = 0, transparentBackSkips = 0, transparentOutSkips = 0;
    bool transparentDepthWritten = false;
    unsigned focusFirst = 0, focusLate = 0, focusHalf = 0;  // focus's CForwardRender after O3: draws by target
    // CPostForwardBlurRender of eye 0 in O3 frames: outer's draws, focus's (the session's), the warning went out.
    unsigned long long blurOuter = 0, blurFocus = 0;
    bool blurWarned = false;
};
TestLiveState TestLiveGet();
// The next `raise` live passes fault in their end before the game's state is back; reset: the session's count of faults
// back to zero (the live pass on again).
void TestLiveFault(int raise, bool reset);
// mvr_forward_other and mvr_gbuffer_with_forward as the ini would set them.
void TestSetForwardOther(bool on);
void TestSetGbufferWithForward(bool on);
// The four views in the smoke: stand-ins for clones::WantFourSlices and clones::IsScratchArray, an exception at the n-th
// draw with several views, the session's counters.
using WantFourFn = void (*)(ID3D11Resource* res, bool ownClones);
struct RightFns {  // stand-ins for clones::WantRight, RightOf and SetRight
    bool (*want)(ID3D11Resource* shared) = nullptr;
    ID3D11Texture2D* (*of)(ID3D11Resource* shared, UINT* slice) = nullptr;
    void (*set)(bool on) = nullptr;
};
void TestRight(const RightFns& fns);
void TestFour(WantFourFn want, NativeFn scratch);
void TestFourFault(int draw);
void TestPairFault(bool on);  // the driver refuses to switch the views for a draw by MVR
void TestFourVerify(bool on);  // every draw with several views is checked as in mvr_state_track 2
struct TestFourState {
    unsigned long long frames = 0, ran = 0, falls = 0, draws = 0, ltDraws = 0, tailDraws = 0, sunDraws = 0, would = 0;
    bool ready = false;
    unsigned stops = 0;
    std::string why;
    struct Block {
        std::string text;
        unsigned long long n, frames;
        unsigned stops;
        bool soft;
    };
    std::vector<Block> blocks;
    unsigned long long lit = 0, litGiven = 0;  // outer R's early SSAO and lights, those its group got back
    unsigned long long fwd = 0, fwdDraws = 0;  // frames whose forward pass drew every view, its draws
    unsigned long long verified = 0, mismatched = 0;  // draws checked against the state bound, those that differ
    unsigned long long fwdWould = 0;               // observe: frames whose forward pass too could have drawn every view
    unsigned long long litDraws = 0, litWrites = 0;  // draws of outer L's SSAO and lights, those that write the G-buffer's depth
    unsigned long long effectsIn = 0, effectsOut = 0;  // rays, flare and screen dirt of both outers, inside CPhase3Render or not
    unsigned fwdStops = 0;
    std::string fwdWhy;
    unsigned long long pairDraws = 0, pairNot = 0;  // mvr_four_mvr: draws by it, draws of such a pass by four instances
    std::string pairWhy;                            // why the frame has none
    unsigned held = 0;  // textures the four views hold besides the copies: outer R's images and masks, its velocity depth
};
TestFourState TestFourGet();
// B19: the session's live track counters (per eye: renders and builds skipped, renders run) and the stop.
struct TestLiveTrackState {
    unsigned long long skipped[2] = {}, builds[2] = {}, ran[2] = {}, checked = 0, reads = 0;
    bool stopped = false;
    std::string why;  // the latest reason a render ran
};
TestLiveTrackState TestLiveTrackGet();
// mvr_livetrack_mvr in the smoke: outer's live track passes with MVR, those that wrote focus's clones, the last one's
// draws and copies, its failure.
struct TestLtState {
    unsigned passes = 0, ok = 0, draws = 0, copyIns = 0, clearFills = 0, copiedBack = 0, sliceTargets = 0;
    std::string why;
};
TestLtState TestLtGet();
// qvfr_proxy_smoke --clones: the view of its live track map focus eye `eye` reads in outer's passes, as right after its
// early run (map: outer's or the game's), on the clones module's clones. Null: none.
ID3D11ShaderResourceView* TestEarlyMap(ID3D11DeviceContext* c, int eye, ID3D11Resource* map, DXGI_FORMAT fmt);
// O1 step 3: the session's draws checked in mvr_state_track 2 and their mismatches (PS, slot 3 and views together).
void TestStateCheck(unsigned long long& checks, unsigned long long& mismatches);

}  // namespace qvfr::mvrpass
