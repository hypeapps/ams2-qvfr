// Clones of the engine's eye-size targets: smaller targets for outer or focus (M7.3, M7.4; docs/ams2-renderer.md).
//
// The game renders at the larger of the outer and focus sizes per axis. A set of views (outer or focus) whose own size
// differs from it renders into clones in its own size. Hooks on the engine's texture and render target factory list
// every texture and render target in the game's render size or its 1/2 ... 1/32; the destructor hooks drop them. In
// the first eye groups of a list (learning) the D3D11 hooks note which of them outer and focus write: a set gets clones
// of the targets it writes. Outer keeps a target focus reads but does not write (focus needs outer's data).
// Issue #10: a learning group counts only when its kind writes a listed texture in the game's size (the groups of
// loading frames draw almost nothing); a set with no clone in the game's size gets none. A listed texture neither kind
// wrote while learning, bound as a target while clones are in, starts the learning again (what was seen stays).
//
// While a group of that set runs, the engine objects hold the clone's D3D11 texture, views and size instead of their
// own (texture +0x58, its views, size +0x68; render target view arrays and size +0x24), the device's render target size
// of each command context (+0x9b18) and the postprocess object's scene size (device+0x17b0, +0x100) say the clone's
// size, and the D3D11 state bound at that moment is translated the same way. A viewport set for an original while a
// clone is bound is counted (and scaled with [debug] clones_viewport_fix). Engine passes that keep their own D3D11
// views of a target are caught in D3D11: in a group with clones a bind, clear or copy of a cloned original goes to its
// clone (a view made on the clone when needed), in the other eye groups a clone goes back to its original ([debug]
// clones_bind_fix). After the group everything goes back.
// Outside the groups of a frame outer drew into clones, a shader resource view of a texture only outer writes goes to
// outer's clone (the desktop mirror reads the left eye's image there; its original is not written any more).
// In the first groups with clones (proof) the hooks count accesses to the originals of cloned targets that were not
// translated (none expected) and to the clones.
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>

namespace qvfr::clones {

// Outer and Focus: a view's size (O), for the whole group, or with DLSS SR only after the TAA resolve. OuterScene and
// FocusScene (DLSS SR, docs/dlaa-plan.md S1/S2): the render size (R) of the scene phase, until the TAA resolve's draw.
// A group is of one kind (outer or focus); learning is per kind.
enum Set { Outer = 0, Focus = 1, OuterScene = 2, FocusScene = 3 };
constexpr int kSets = 4;
inline Set KindOf(Set s) { return (Set)(s & 1); }
inline Set SceneOf(Set s) { return (Set)((s & 1) | 2); }

// VR_Init on the supported exe (quad mode): factory and destructor hooks. False: no clones in this process.
bool InstallEngineHooks();
// First Submit: D3D11 hooks on the immediate context (they only count in learning and proof groups, and track the
// bound target and the viewport while clones are in).
void InstallD3DHooks(ID3D11DeviceContext* imm);
// The sizes of this VR session (0 = none): the game's render size (targets in it and its fractions are listed) and
// what outer and focus want. A set whose size differs from the game's gets clones.
void SetSizes(uint32_t gameW, uint32_t gameH, uint32_t outerW, uint32_t outerH, uint32_t focusW, uint32_t focusH);

// Render thread. Each call guards itself: a fault turns clones off for the session and puts the originals back.
// Frame start: a swap left over is put back, new objects are sorted, a changed list starts learning again, the clones
// are made after learning. `enabled`: clones wanted now (setting, hotkey, focus window on).
void OnFrameStart(ID3D11DeviceContext* imm, bool enabled);
// Eye group CBeginEye, before the engine's Execute. `viewSize`: the set itself even while DLSS SR wants its scene set.
void BeginGroup(ID3D11DeviceContext* imm, Set set, bool viewSize = false);
void EndGroup(ID3D11DeviceContext* imm);             // eye group CEndEye, after the engine's Execute (no-op without Begin)
// DLSS SR (docs/dlaa-plan.md S1 in stereo, S2 in quad views; sr.h, dlaa.cpp): the scene phase of an eye group (until
// the TAA resolve's draw) renders into the scene set of its kind at the render size. In the learning groups MarkTaa at
// the TAA draw ends the scene phase: a texture gets a scene clone when its kind writes it before the draw and it is not
// the draw's target; one used after it too is carried (the scene clone's contents go into the kind's texture of the
// view size, the post set's clone or the original, at the TAA draw). From SceneEnd to the group's end the group runs in
// its kind's post set (Outer or Focus) when that has clones, else with the originals.
void SetStereoSr(bool on);                    // before the first frame (stereo: no focus groups)
// Quad views, render thread. While the game runs (before SetSceneSizes and OnFrameStart of that frame) turning it on
// watches the groups again from scratch: which textures belong to the scene phase is only noted with SR.
void SetSr(bool on);
// The scene sets' sizes (0 = no scene set for that kind): BeginGroup(kind) puts the kind's scene set in. Render thread,
// before OnFrameStart; with clones ready a change makes them again at that frame start, without learning.
void SetSceneSizes(uint32_t outerW, uint32_t outerH, uint32_t focusW, uint32_t focusH);
// Quad views, render thread, before OnFrameStart: DLSS runs in this frame, so the groups use the scene sets (else
// each group stays in its post set, as without DLSS SR). Stereo (SetStereoSr): always on.
void SetSrActive(bool on);
void MarkTaa(ID3D11DeviceContext* imm);       // learning: the TAA draw comes now (its target bound)
// While a scene set is in: the carried textures' scene clones and where they go (the post set's clone or the original;
// not referenced; valid until frame start).
// B20 K5b: srcSlice / dstSlice (when not null) the array slice each is in (0: a texture of its own, or its slice 0): a
// focus scene clone that is a three-slice array (WantSceneSlices), a focus clone that is slice 1 of an engine array.
int CarryList(ID3D11Texture2D** clone, ID3D11Resource** dest, int max, UINT* srcSlice = nullptr,
              UINT* dstSlice = nullptr);
// The format of a render target view the game has on the texture `tex` belongs to (the engine's texture, one of its
// clones or twins), through any set's clone of that view; DXGI_FORMAT_UNKNOWN when none is known.
DXGI_FORMAT TargetViewFormat(ID3D11Resource* tex);
// A scene set is in now (the group's scene phase with clones).
bool SceneIn();
// The SR probe (sr_probe.h), render thread: an eye group with DLSS SR's scene sets runs now (its kind, the phase, its
// number in the frame from 1, the render, view and game sizes). False outside one.
struct SrGroup {
    int kind = 0;       // Outer or Focus
    bool post = false;  // after the TAA resolve's draw
    int group = 0;
    uint32_t rw = 0, rh = 0, ow = 0, oh = 0, gw = 0, gh = 0;
};
bool SrGroupNow(SrGroup& out);
// Any thread, lock-free: an eye group with DLSS SR is after its TAA resolve's draw now (SceneEnd to the group's end).
bool SrPostNow();
// At the TAA draw while a scene set is in: it goes out as at CEndEye (fields, size constants, viewport, the bound
// state) and the kind's post set goes in when it has clones; until the group ends the bind fix sends views of the
// scene clones to the textures of the view size. False: no scene set was in.
bool SceneEnd(ID3D11DeviceContext* imm);
// From quad's OMSetRenderTargets hook, before the real call: the targets to bind instead of the engine's (bind fix;
// `rtvOut` holds 8 entries). False: bind the engine's as they are.
bool MapTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
                ID3D11RenderTargetView** rtvOut, ID3D11DepthStencilView** dsvOut, void* caller);
// From quad's OMSetRenderTargets hook, after the real call with what was bound (render target binds count as writes).
// `caller`: the engine's return address.
void OnOMSetRenderTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv,
                          ID3D11DepthStencilView* dsv, void* caller);
// The engine's texture behind a clone, or `res` itself (a group's output may be the clone of a Submit texture).
void* Original(void* res);
// Render thread (MVR gate B8): the clone of the engine's texture `res` in `set` (not referenced; valid until the next
// frame start), null when it has none or the clones are not ready.
ID3D11Texture2D* CloneOf(ID3D11Resource* res, Set set);
// Render thread: a group of `set` runs now with its clones in the engine objects.
bool SwappedIn(Set set);
// Focus R's own clones (MVR gate B9d). Focus L and R share one set of clones; a focus clone that outer's groups write
// for an eye before the focus groups run (the early SSAO and lights, the live forward pass) gets a second texture, the
// twin, for focus R. While eye 1 is chosen, focus's swap, CloneOf(…, Focus) and the bind fix give the twin in its place
// (clones without a twin stay shared). Original() of a twin is the engine's texture.
// Render thread, at the start of each eye group: the focus eye of the work that follows (0 L, 1 R).
void SetFocusEye(int eye);
int FocusEye();
// B20 K4: with DLSS SR running in this frame (SetSrActive) the twin is of the focus scene clone when the texture has one
// (CloneOf(…, FocusScene) and the focus scene set's swap give it to eye 1 too), else of the focus clone.
// view: of the clone at focus's view size, CloneOf(original, Focus), also then.
// Render thread: `original`'s focus clone gets a twin at the next frame start (no-op without a focus clone).
void WantTwin(ID3D11Resource* original, bool view = false);
// Render thread: `original`'s focus clone (as WantTwin picks it) has its twin now.
bool HasTwin(ID3D11Resource* original, bool view = false);
// B20 K4: focus at the game's size with outer smaller (the MVR corner layout) gets an identity focus set: each texture
// focus writes is its own focus clone (views of ours on the engine's texture, no memory), so focus R's twins of the
// textures outer's groups write for it work as with clones of their own. A change drops the clones (learned again).
void SetFocusIdentity(bool on);
// Outer and focus both at the game's size: focus gets clones of its own at that size all the same. The MVR passes draw
// focus in outer's groups, while outer's images are still in the engine's textures. A change drops the clones (learned
// again).
void SetFocusOwn(bool on);
// Render thread: `res` is a clone or twin of any set (an identity focus clone too).
bool IsClone(ID3D11Resource* res);
// MVR gate B17 (docs/mvr.md): two-slice arrays in place of the engine's own textures. mvr_pass asks for the targets of
// outer's G-buffer pass (B12: and the multisampled ones of its forward pass, the arrays then multisampled too); at the
// next frame start each listed texture whose object still holds it gets a Texture2DArray
// of 2 slices with its description (a depth format also with a shader view bind), slice 0 starting with its contents.
// The array and views like the engine's on it (a TEXTURE2D view of an array is slice 0) go into the texture object's
// fields and the render targets' view arrays, so the engine draws and reads slice 0 itself and MVR's view 1 needs no
// copy back. The engine's own texture and views stay alive: a hooked call that still reaches them (a view kept outside
// the objects) goes to the array (a view made on it when needed), and CopyResource between an array and a single
// texture (or two arrays) copies slice 0 only. Before the engine destroys an object, at a new game size, at VR_Shutdown
// and on a fault the engine's own values go back. Made arrays drop the clones once: they are made again from the new
// views (single textures as before). Render thread.
// B12 step 5 (docs/mvr.md, [debug] mvr_ms_slices): `slices` 3 for the forward pass's multisampled targets. The focus
// clone of a three-slice array is then the array itself: focus L's swapped fields and translated views see slice 1,
// focus R's (its twin) slice 2, in the focus clones' size (the engine's size fields and the viewport check say focus's
// size; the corner at the top left). No texture of its own, nothing copied when the twin is made.
// B20 K5 (`outerSlice`, three slices): outer smaller than the game's size (the MVR corner layout), its clone of the
// array is the array too: outer's swapped fields and views are like the engine's (slice 0), the size fields and the
// viewport check say outer's size (the corner at the top left of slice 0). Focus's clones are slices 1 and 2 as above.
void WantArray(ID3D11Resource* original, UINT slices = 2, bool outerSlice = false);
// The four views of outer L's passes (mvr_pass, mvr_four_views): `original` (the engine's texture or already an array of
// ours) gets an array of four slices at the next frame start, a smaller one is made again. `ownClones`: focus's clones of
// it stay textures of their own, slices 1..3 are the pass's (else slices 1 and 3 are focus L's and focus R's clones).
// Render thread.
void WantFourSlices(ID3D11Resource* original, bool ownClones);
// Any thread, lock-free: `res` is an array whose slices from 1 on are no clones (WantFourSlices with ownClones).
bool IsScratchArray(ID3D11Resource* res);
// Outer R's own copies of targets both outers draw into (mvr_pass, the four views of the forward pass): outer R's SSAO and
// lights run in outer L's group, whose forward pass still reads outer L's images. `shared`: the texture as outer L has it
// bound (the engine's, an array of ours or outer's clone). Its copy is slice kRightSlice of an array of four slices, else a
// texture of its own, made at the next frame start. While SetRight is on, every bind, clear, copy and resolve of the shared
// texture goes to the copy (as the bind fix; the engine's fields stay: both outers have one size). Dropped with the clones.
// Render thread.
constexpr UINT kRightSlice = 2;
bool WantRight(ID3D11Resource* shared);  // false: a texture that cannot have one
ID3D11Texture2D* RightOf(ID3D11Resource* shared, UINT* slice = nullptr);  // not referenced; null: none now
void SetRight(ID3D11DeviceContext* imm, bool on);  // inside an outer group; no-op without copies
bool RightIn();
void DropRight();
// B20 K5b with DLSS SR (docs/mvr.md): `original`'s focus scene clone becomes a three-slice array of ours (single-sample,
// one mip, focus's render size) when the clones are made again at the next frame start. Focus L's swapped fields and
// translated views see slice 1, focus R's (its twin, no memory of its own) slice 2; slice 0 is the MVR pass's scratch
// (view 0). A copy or resolve of the array in a focus scene group goes to the group's slice. Render thread.
void WantSceneSlices(ID3D11Resource* original);
// Any thread, lock-free: `res` is one of these arrays.
bool IsArray(ID3D11Resource* res);
// Render thread (B20 K5): `res` is an array whose outer clone is its own slice 0; w, h: outer's corner of it.
bool OuterSlice(ID3D11Resource* res, uint32_t* w = nullptr, uint32_t* h = nullptr);
// Render thread: the slice of `original`'s array that focus's work of `eye` uses as its clone (1 focus L, the last one
// focus R with its twin, 1 for focus R before its twin is made), 0 when the focus clone is a texture of its own (or none).
// w, h: focus's size of the slice clone (when not null and the result is not 0). B20 K5b: with DLSS SR running (the
// focus scene clone as WantTwin picks it) the slice of the focus scene clone's array (WantSceneSlices); view: of the clone
// at focus's view size, CloneOf(original, Focus), also then.
int FocusSlice(ID3D11Resource* original, int eye, uint32_t* w = nullptr, uint32_t* h = nullptr, bool view = false);
// Any thread: changes whenever the clones are dropped (views kept on old clones would keep them alive).
uint32_t Generation();
// Any thread: changes whenever outer R's own copies are dropped (Generation() does not when they go alone, DropRight).
uint32_t RightGeneration();
// The engine device's size constants (device from the factory hook): the render target size of command contexts
// 0..3 (+0x9b18, stride 0xe60) and the postprocess object's scene size (+0x100). False: no device yet or not
// readable. S1 probe (mvr_pass task map).
bool EngineSizes(float rt[4][2], int post[2]);
// Render thread: while one lives, this thread's D3D11 calls pass the clones' hooks as they are (no bind fix, not
// observed). The MVR forward test (gate B9c) copies focus's clones inside outer's group, where the bind fix would put
// the originals in their place.
class RawScope {
public:
    RawScope();
    ~RawScope();
    RawScope(const RawScope&) = delete;
    RawScope& operator=(const RawScope&) = delete;

private:
    bool prev_;
};
// Render thread: the clones are made, wanted in this frame and their list unchanged (a group of a set with clones
// would get them now). MVR forward step 1 swaps focus's in inside outer's group only then (not while learning).
// `outerIn`: outer's own set may be in (B20 K3: outer's clones or scene clones during its group), no other set.
bool IsReady(bool outerIn = false);
// For a shot: up to `max` clones of `set` (not referenced; valid until the next frame start) with a label each
// ("<set>_NN_<w>x<h>_f<format>_<role>", NN as in the list order of the log). Returns the count.
int ListForShot(Set set, ID3D11Resource** out, char (*labels)[64], int max);

// While an outer group runs with an array whose slice 0 is outer's clone (the multisampled forward targets in the
// corner layout), PS constant buffer mvrps::kMsDimsSlot holds outer's size with dxbc::kMsDimsMagic, so
// the pixel shaders with the size clamp (dxbc::PatchPsMsDims: the bloom and luminance passes that turn a UV into texels
// by the texture's size) read outer's corner, not the whole array. From the PSSetConstantBuffers(1) hooks, after the
// game's call: a bind over the slot during such a group puts the buffer back. Render thread.
void OnPsConstantBuffers(ID3D11DeviceContext* c, UINT start, UINT num);
// Live switch (quad "ms_dims"): off leaves the slot unbound, so the clamped shaders read as the original.
void SetMsDims(bool on);
bool GetMsDims();

std::string Describe();      // one part of the summary line
void LogStats(bool totals);  // a stats line, with the session totals at the end
// [debug] clones_map_cache (live): binds whose views all map to themselves skip the lock. 0: no cache; 1: a cache whose
// entries last until the maps or the state change (every group begin and end); 2: per view the states it maps to
// itself in, until the maps' contents change (a view made at an address drops its entry); 3: as 2, each hit also mapped
// through the lock and compared (mismatches logged).
void SetMapCache(int mode);
int GetMapCache();
uint64_t MapMismatches();  // mode 3's mismatches, so far
uint64_t MapChecked();     // mode 3's hits checked through the lock, so far
// Focus's live track map (the targets only a focus group's CLiveTrackRender writes) in clones at the game's size, not
// focus's: the map is read by screen UV. A change makes the clones again at the next frame start.
void SetLiveTrackFull(bool on);
bool GetLiveTrackFull();
// A focus group's CLiveTrackRender starts (true) or ends: its writes are noted as the map's.
void LiveTrackTask(bool running);
// O1: PSSetShaderResources calls on the immediate context that reach slot kPsWatchSlot or above (any caller, the
// proxy's own too), counted: mvr_pass binds its t21..t26 (mvrps::kTexBase) again only when they may have changed.
constexpr UINT kPsWatchSlot = 21;
uint32_t PsHighSlotsGen();
// O1 step 3: the view at PS slot `slot` of context `c` without PSGetShaderResources when the PSSetShaderResources hook
// saw that slot's latest bind on the immediate context since the latest NewPsViewEpoch (else read back once and kept for
// the epoch). Not referenced: valid while bound. Render thread. A new epoch at each MVR pass's begin covers any state
// change the hook does not see (SwapDeviceContextState of DLSS, ClearState), none of which runs inside a pass.
void NewPsViewEpoch();
ID3D11ShaderResourceView* PsView(ID3D11DeviceContext* c, UINT slot);
uint64_t PsViewReads();  // PsView calls that read the slot back, so far
// qvfr_proxy_smoke --clones: the map cache's binds without and with the lock so far; true while a group watches
// (learning or proof: no cache).
bool TestMapCache(uint64_t& hits, uint64_t& locked);
// qvfr_proxy_smoke --clones: a view made at v as the device hooks see it; the views they saw made so far.
void TestViewMade(void* v);
uint64_t TestViewsMade();
void Shutdown();             // VR_Shutdown: originals back, clones released, lists cleared (hooks stay)

// qvfr_proxy_smoke --clones: fake engine objects without the engine hooks.
void TestRegister(bool renderTarget, void* obj);
void TestDestroy(bool renderTarget, void* obj);
void TestSetDevice(void* device);  // fake engine device (size per context at +0x9b18, postprocess object at +0x17b0)
struct TestState {
    int phase = 0;  // 0 waiting, 1 learning, 2 ready, 3 failed, 4 not needed
    int textures = 0, renderTargets = 0, entries = 0;
    int clones[kSets] = {};
    bool swapped = false;
    uint64_t cloneUses = 0, leaks = 0, translated = 0, viewportsFixed = 0, viewportMismatches = 0;
    uint64_t bindsToClone = 0, bindsToOriginal = 0, lazyViews = 0, readsAfter = 0;
    int twins = 0, twinViews = 0;
    int targets = 0;  // target views with sizes for the viewport check, all sets
    int arrays = 0;  // B17
    uint64_t arrayFixes = 0, arrayLazy = 0, arrayCopies = 0;
    uint64_t sliceResolves = 0, sliceResolveFails = 0, sliceCopies = 0;  // B20 K5
    int sceneSlices = 0;  // B20 K5b with DLSS SR: focus scene clones that are three-slice arrays
    // Issue #10: learning groups counted per kind (outer, focus), not counted, lists watched again, sets off.
    int learned[2] = {};
    uint64_t learnSkipped = 0, relearns = 0;
    bool setFailed[2] = {};
};
TestState TestGet();

}  // namespace qvfr::clones
