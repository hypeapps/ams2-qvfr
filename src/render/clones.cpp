#include "clones.h"

#include <d3d11_3.h>
#include <intrin.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common.h"
#include "context_hooks.h"
#include "hook_prof.h"
#include "hooks.h"
#include "mvr_pass.h"
#include "mvr_ps.h"        // mvrps::kMsDimsSlot
#include "mvr_ps_patch.h"  // dxbc::kMsDimsMagic

#pragma intrinsic(_ReturnAddress)

namespace qvfr::clones {

namespace {

using hooks::Id;
using hooks::Module;

// Engine object layout, AMS2AVX.exe build aa43bd68 (M7.1, M7.3 and M7.4, docs/ams2-renderer.md).
// Texture object (0x108 B, vtable 0x21192f8, ctor 0x1699170, dtor 0x169c280): the D3D11 texture at +0x58, its views
// after it (the dtor releases +0x58, +0x60, +0x70, ...), u16 width and height at +0x68/+0x6a, the name (engine string)
// at +0xf0.
constexpr size_t kTexRes = 0x58;
constexpr size_t kTexSize = 0x68;
constexpr size_t kTexEnd = 0x108;
constexpr size_t kTexName = 0xf0;
// Render target object (0xd0 B, vtable 0x21148f8, dtor 0x164e760): u16 size at +0x24/+0x26, u16 counts at +0x64
// (depth views) and +0x66 (color views); view arrays +0x78 (RTV), +0x80 (resolve RTV, may be null), +0x88 (second RTV),
// all +0x66 long, and +0x90 (DSV), +0x64 long; the name at +0xb8. Its textures (+0x98, +0xa0, +0xb0) are texture objects.
constexpr size_t kRtSize = 0x24;
constexpr size_t kRtDepthCount = 0x64, kRtViewCount = 0x66;
struct RtArray {
    size_t off, countOff;
};
constexpr RtArray kRtArrays[] = {{0x78, kRtViewCount}, {0x80, kRtViewCount}, {0x88, kRtViewCount}, {0x90, kRtDepthCount}};
constexpr size_t kRtName = 0xb8;
constexpr unsigned kMaxRtViews = 16;
// Engine device (the first argument of CreateTexture): per command context k (0..3) the bound render target's size as
// two floats, and a byte that marks the context's constants dirty. These fields move between game builds, so their
// offsets come from the resolver (InstallEngineHooks, before a hook sees the device).
size_t g_devRtSize = 0, g_devStride = 0, g_devDirty = 0;
constexpr int kDevContexts = 4;
// The device's postprocess object (getter: device vtable +0x440) keeps the scene size as two ints at +0x100/+0x104;
// its tonemap (0x16319c0, called through vtable +0x190 by the task 0x9d4900) runs only when the scene texture has that
// size, so a group with clones needs the clone's size there (M7.4 run 7).
size_t g_devPost = 0;
constexpr size_t kPostSize = 0x100;

constexpr int kLearnGroups = 16;   // groups of each set watched before the clones are made (8 frames)
constexpr int kProofGroups = 240;  // groups of a set watched after its clones went in (120 frames)
constexpr int kProofDetail = 8;    // leaks counted per group for the first proof groups
constexpr int kMaxLeakLogs = 12;
constexpr int kMaxOtherLogs = 24;
constexpr int kMaxResetLogs = 20;
constexpr int kMaxCallerLogs = 16;
constexpr size_t kMaxPending = 1 << 18;
constexpr UINT kSrvSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
constexpr UINT kUavSlots = D3D11_PS_CS_UAV_REGISTER_COUNT;
constexpr UINT kMaxViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

enum Phase { Waiting, Learning, Ready, Failed, NotNeeded };
const char* const kPhaseNames[] = {"waiting", "learning", "ready", "failed", "not needed"};
const char* const kSetNames[] = {"outer", "focus", "outer scene", "focus scene"};
enum Use { Read, Write };

// A size that is the game's render size divided by d, each axis rounded down or up.
struct Frac {
    int d = 0;
    bool upW = false, upH = false;
};

struct Tex {
    uint8_t* obj = nullptr;
    ID3D11Resource* res = nullptr;  // the engine's (owned by the object, not referenced here)
    D3D11_TEXTURE2D_DESC desc{};
    Frac fr;
    char name[64] = "";
    bool sizeField = false;              // u16 at +0x68/+0x6a match the D3D11 description
    bool read[2] = {}, written[2] = {};  // seen in the groups of each kind (outer, focus) while learning
    ID3D11Texture2D* clone[kSets] = {};  // ours, per set
    int views[kSets] = {};               // view fields swapped
    // Focus R's own copies (MVR B9d), ours: twin[0] of clone[Focus], twin[1] of clone[FocusScene] (B20 K4, DLSS SR).
    // An identity focus clone (clone[Focus] == res, B20 K4) has a twin of the engine's texture itself.
    ID3D11Texture2D* twin[2] = {};
    bool twinWanted[2] = {};  // made at the next frame start
    // B12 step 5 (mvr_ms_slices): clone[Focus] (and the twin) is res itself, a three-slice array of ours: focus L's
    // views see slice `slice`, the twin's slice `twinSlice` (the last one of the array), in focus's size sw x sh. 0: a
    // texture of its own.
    int slice = 0, twinSlice = 0;
    uint32_t sw = 0, sh = 0;
    // B20 K5 (WantArray with outerSlice): clone[Outer] is res itself too, its views (the engine's kind: slice 0) in
    // outer's size osw x osh, the corner at the top left (outer smaller than the game's size).
    bool oslice = false;
    uint32_t osw = 0, osh = 0;
    // B20 K5b with DLSS SR (WantSceneSlices): clone[FocusScene] is a three-slice array of ours (focus L's views slice
    // 1, twin[1] the same array with views of slice 2, slice 0 the MVR pass's scratch); sceneSlicesWanted: made so at
    // the next build of the clones.
    bool sslice = false, sceneSlicesWanted = false;
    // DLSS SR (SetStereoSr, SetSr): per kind, in the learning groups, written before the TAA resolve's draw (scene),
    // used after it (post), the target of that draw (taaOut: the TAA history, written in the output size).
    bool scene[2] = {}, post[2] = {}, taaOut[2] = {};
    // Focus's live track map: written in a focus group's CLiveTrackRender (kept across lists) and nowhere else in focus
    // groups but by clears. ltFull: focus's clones of it are at the game's size (built so in this list).
    bool ltW = false, otherW = false, ltFull = false;
};
struct Rt {
    uint8_t* obj = nullptr;
    uint16_t w = 0, h = 0;
    Frac fr;
    char name[64] = "";
    int views[kSets] = {};  // array entries swapped
};
// One field of an engine object (a pointer, 8 bytes, or a u16 size pair, 4 bytes): the original outside the set's
// groups, the clone's inside one.
struct Entry {
    uint8_t* obj;
    uint8_t* addr;
    int bytes;
    uint64_t orig, clone;
};
// A render target or depth view of a clone: its size and the original's (at the view's mip).
struct Target {
    uint32_t cw = 0, ch = 0, ow = 0, oh = 0;
    char name[64] = "";   // the texture's
    bool ltFull = false;  // a focus clone of the live track map at the game's size
};

struct SetState {
    bool wanted = false;  // its size differs from the game's
    uint32_t w = 0, h = 0;
    bool failed = false;  // its clones could not be made for this list
    int learned = 0;      // groups watched in this list
    std::vector<Entry> entries;
    std::unordered_map<void*, void*> fwd, back;  // D3D11 view: original -> clone, clone -> original
    std::unordered_map<void*, Target> targets;   // clone RTVs and DSVs
    // Proof
    int proofLeft = 0, proofGroup = 0;
    uint64_t cloneUses = 0, leakReads = 0, leakWrites = 0, fixed = 0;
    uint64_t detail[kProofDetail] = {};
    int leakLogs = 0;
    bool changedLogged = false;
};

struct Counters {
    uint64_t swaps[kSets] = {}, translated = 0, lateRestores = 0, changed = 0, lists = 0;
    uint64_t vpMismatch = 0, vpFixed = 0, vpOutside = 0, devSizes = 0, postSizes = 0;
    uint64_t fixFwd = 0, fixBack = 0, lazy = 0, sizeMismatch = 0;
    uint64_t twinSwaps = 0;  // focus swaps for eye 1 (with focus R's twins when there are any)
    uint64_t arrFix = 0, arrLazy = 0;  // B17: binds and copies of a replaced texture's own views (made on the array)
    uint64_t learnSkipped = 0;  // learning groups not counted: no listed texture in the game's size written (issue #10)
    uint64_t afterReads = 0;    // LiveAfter: originals only outer writes, read outside the groups, sent to its clones
    uint64_t relearns = 0;      // lists watched again: a target the learning missed was bound (issue #10)
};

std::mutex g_cm;
bool g_installed = false;  // all four engine hooks in place
bool g_failed = false;     // a fault or a missing hook: no clones for the rest of the process
Phase g_phase = Waiting;
uint32_t g_gameW = 0, g_gameH = 0;
SetState g_set[kSets];
uint8_t* g_dev = nullptr;              // engine device
ID3D11DeviceContext* g_imm = nullptr;  // not referenced (gpu.cpp holds it)
uintptr_t g_d3dLo = 0, g_d3dHi = 0;    // module of the D3D11 runtime's object vtables
bool g_d3dHooked = false;
bool g_enabled = false;
bool g_dirty = false;    // the list of objects or the sizes changed
bool g_srTurnedOn = false;  // SetSr turned SR on while the game runs: why the list is watched again
bool g_quietBuild = false;  // the next build follows a live size change: its list is the one already logged
bool g_swapped = false;  // clones in the engine objects now (set g_cur)
bool g_inGroup = false;
Set g_cur = Focus;
// Focus R's twins: the focus eye of the work now (SetFocusEye), the eye of the swap in place, and per focus clone
// texture or view its twin (focus's views of the twins are also in the back and targets maps of the set whose view they
// twin: Focus, or FocusScene with DLSS SR).
int g_eye = 0, g_swapEye = 0;
// Focus at the game's size with outer there too and clones of its own all the same (SetFocusOwn): not the identity set.
bool g_ownWanted = false;
// B20 K4 (SetFocusIdentity): focus at the game's size with outer smaller gets an identity focus set (each texture focus
// writes is its own focus clone, views of ours on it), so focus R's twins work as with clones of their own.
bool g_identityWanted = false;
std::unordered_map<void*, void*> g_twin;
bool g_twinPending = false;
int g_twinLogs = 0;
int g_resetLogs = 0;
uint64_t g_frame = 0;
bool g_texSizeLogged = false, g_devLogged = false;
// DLSS SR (SetStereoSr, SetSr): the scene sets render the scene phase at the render size; g_stereo: no focus groups.
// g_post = the TAA resolve's draw came in this group. g_kind: the group's kind (Outer or Focus), g_cur the set in.
bool g_sr = false;
bool g_srActive = true;  // quad views: DLSS runs in this frame (SetSrActive)
bool g_srGroup = false;   // this group started in a scene set (SrGroupNow)
int g_groupNo = 0;        // eye groups since the frame start
bool g_stereo = false;
bool g_post = false;
Set g_kind = Outer;
uint64_t g_sceneEnds = 0, g_sceneEndsTot = 0;
// S1: from SceneEnd to the group's end. The passes after TAA were recorded (worker threads) while the clones' sizes
// were in, so a viewport they replay has the render size's fraction; on a target of the eye size it becomes that
// fraction of the eye size (suspected cause of the double image in the first S1 test: the sharpening, windscreen and
// particles drawing into the top left 67% only).
std::atomic<bool> g_postVp{false};
uint64_t g_postVpFixed = 0, g_postVpFixedTot = 0;
std::vector<void*> g_postVpCallers;

std::unordered_map<uint8_t*, bool> g_pending;  // created since the last frame start (true: render target)
std::unordered_map<uint8_t*, Tex> g_tex;
std::unordered_map<uint8_t*, Rt> g_rt;
std::unordered_map<ID3D11Resource*, uint8_t*> g_byRes, g_byClone;
std::vector<IUnknown*> g_owned;  // clone views
std::vector<IUnknown*> g_grave;  // released at the next frame start (on the render thread)

// Learning and proof: what the groups touched.
std::atomic<bool> g_watch{false};
thread_local bool t_internal = false;  // our own D3D11 calls (translation, viewports) are not observed

// Outer's size for the pixel shaders with the multisampled texture size clamp (mvrps::kMsDimsSlot), bound while an
// outer group runs with an array whose slice 0 is outer's clone (the multisampled forward targets in the corner
// layout). Render thread.
ID3D11Buffer* g_msDimsCb = nullptr;  // ours, on g_msDimsDev
ID3D11Device* g_msDimsDev = nullptr;  // not referenced
uint32_t g_msDimsWh[2] = {};
std::atomic<bool> g_msDimsIn{false};
std::atomic<bool> g_msDimsOn{true};
thread_local bool t_msDimsSet = false;  // our own bind (the PSSetConstantBuffers hook leaves it)
std::atomic<uint64_t> g_msDimsBinds{0}, g_msDimsRebinds{0};

void MsDimsUnbind() {
    if (!g_msDimsIn.exchange(false) || !g_imm) return;
    ID3D11Buffer* none = nullptr;
    t_msDimsSet = true;
    g_imm->PSSetConstantBuffers(mvrps::kMsDimsSlot, 1, &none);
    t_msDimsSet = false;
}
std::unordered_set<ID3D11Resource*> g_otherWritten;  // written in learning groups, not listed
std::vector<std::string> g_otherLines;
int g_otherCount[2] = {};
std::vector<void*> g_outsideCallers, g_mismatchCallers;
// Focus's live track map at the game's size: the map is read by screen UV, and at a small size its thin parts (track
// edges, fresh tyre marks) turn into flickering white blocks.
bool g_ltFull = true;
bool g_ltFullPending = false;  // changed: the clones are made again at the next frame start
bool g_inLt = false;           // a focus group's CLiveTrackRender runs
uint64_t g_ltVpScaled = 0;     // viewports of focus's size on a game-size map clone, scaled to it
std::vector<std::pair<float, float>> g_ltVpSeen;  // viewports seen on such clones (logged once each)
Counters g_c, g_ctot;
// Issue #10 (the image broken from the second session on): the eye groups of loading frames draw little or nothing, so a
// list learned on them gave outer clones of 3 small textures while its size went to the engine. A learning group counts
// only when its kind writes a listed texture in the game's size (g_groupFull); the others are counted apart, per kind.
bool g_groupFull = false;
int g_learnSkipped[2] = {};
// Issue #10: while clones are in, a listed texture neither kind wrote while learning was bound as a target (the learning
// missed it): it counts as written by that kind, and the groups are watched again at the next frame start.
int g_missed = 0;
char g_missedWhat[192] = "";

// Viewport while clones are in: what the engine asked for, what is set, the bound target.
std::atomic<bool> g_vpActive{false};
UINT g_vpN = 0;
D3D11_VIEWPORT g_vpWant[kMaxViewports] = {}, g_vpSet[kMaxViewports] = {};
UINT g_vpSetN = 0;
void* g_bound = nullptr;  // first RTV, else the DSV, as bound now
std::vector<void*> g_callers;

// Bind fix (M7.4): engine passes that keep their own D3D11 views of a target bypass the swapped fields. While an eye
// group runs with clones listed, every hooked bind, clear and copy goes through the maps: LiveSwap (a group with clones
// in) original -> clone, LiveBack (an eye group without them) clone -> original.
// LiveAfter: outside the eye groups, once an outer group of this frame drew into its clones. The original of a texture
// only outer writes is stale then, and the game still reads one: the desktop mirror samples the left eye's tonemapped
// image after the last eye group. A shader resource view of such a texture goes to outer's clone.
enum Live { LiveOff = 0, LiveSwap = 1, LiveBack = 2, LiveAfter = 3 };
std::atomic<int> g_live{LiveOff};
// O1 step 2: binds whose views all map to themselves (nearly all of them) skip the mutex. A direct-mapped cache on the
// render thread (the immediate context's only user) holds views that mapped to themselves at a generation; every change
// of the maps, of the live mode, of the set or of the eye (and every group begin and end) starts a new generation.
// Learning and proof groups (Watching) always take the locked path, which also counts the fixes and logs new callers.
std::atomic<uint32_t> g_mapGen{1};
// The view cache's generation (kMapViews): only a change of the maps' contents starts a new one, not a change of state.
std::atomic<uint32_t> g_contentGen{1};
void MapsChanged() {
    g_mapGen.fetch_add(1, std::memory_order_acq_rel);
    g_contentGen.fetch_add(1, std::memory_order_acq_rel);
}
void UpdateFastBit();
// The live mode, the set, the eye or the post phase changed: what a view maps to may differ, the maps did not.
void StateChanged() {
    g_mapGen.fetch_add(1, std::memory_order_acq_rel);
    UpdateFastBit();
}
void SetLive(int v) {
    g_live = v;
    StateChanged();
}
struct SameEntry {
    void* v = nullptr;
    uint32_t gen = 0;
};
constexpr size_t kSameCache = 4096;
SameEntry g_same[kSameCache];
size_t SameSlot(const void* v) { return ((uintptr_t)v >> 4) & (kSameCache - 1); }
bool g_outerDrawn = false;       // an outer group of this frame ran with its clones in
bool g_afterLogged = false;
std::atomic<uint64_t> g_sameHits{0}, g_sameMiss{0};
uint64_t g_sameHitsTot = 0, g_sameMissTot = 0;
// [debug] clones_map_cache (live): kMapLocked every bind through the lock, kMapGen the cache above (one generation for
// maps and state), kMapViews the view cache below, kMapCheck that cache with every hit also mapped through the lock and
// compared.
enum MapMode { kMapLocked = 0, kMapGen = 1, kMapViews = 2, kMapCheck = 3 };
std::atomic<int> g_mapMode{kMapViews};
// kMapViews: per view the states (live mode, set, eye, post phase; StateBit) it maps to itself in, valid while the maps
// keep their contents (g_contentGen). 4-way sets of one cache line, by a Fibonacci hash of the address. Written on the
// render thread (the immediate context's only user); a view made at an address drops its entry (ViewMade, any thread).
constexpr size_t kViewWays = 4, kViewSetBits = 11;
struct alignas(64) ViewSet {
    std::atomic<void*> v[kViewWays] = {};
    uint32_t gen[kViewWays] = {};
    uint32_t mask[kViewWays] = {};
};
ViewSet g_views[size_t(1) << kViewSetBits];
uint32_t g_viewVictim = 0;
__forceinline ViewSet& ViewSetOf(const void* v) {
    return g_views[((uintptr_t)v * 0x9E3779B97F4A7C15ull) >> (64 - kViewSetBits)];
}
// Precomputed fast-path state bit: 0 = not live and not watching, kFastSlow = watching or non-kMapViews mode,
// otherwise the current StateBit(). Updated whenever any input state changes.
constexpr uint32_t kFastSlow = 1u << 31;
std::atomic<uint32_t> g_fastBit{0};
// Render thread counters (no locked increments, only that thread writes them); the log takes the difference to its
// previous reading.
std::atomic<uint64_t> g_viewHits{0}, g_viewMiss{0}, g_viewChecked{0}, g_viewMismatch{0};
uint64_t g_viewHitsLog = 0, g_viewMissLog = 0, g_viewCheckedLog = 0, g_viewMismatchLog = 0;
std::atomic<uint64_t> g_viewsMade{0};  // views the device hooks saw made (any thread)
bool g_devHooked = false;
int g_mismatchLogs = 0;
uint64_t g_contentSig = 0;  // OnFrameStart: the lists' sizes and the phase as of the latest frame start
__forceinline void Bump(std::atomic<uint64_t>& c) {
    c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
__forceinline void Bump32(std::atomic<uint32_t>& c) {
    c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
std::atomic<uint32_t> g_psHighGen{0};  // PsHighSlotsGen
// O1 step 3 (PsView): the views each PS slot of the immediate context got from its latest PSSetShaderResources since
// the epoch began (after the bind fix: what is really bound), and that epoch. Render thread only.
struct PsSlot {
    ID3D11ShaderResourceView* v = nullptr;
    uint32_t epoch = 0;
};
PsSlot g_psSlot[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
uint32_t g_psEpoch = 1;
uint64_t g_psViewReads = 0;  // PsView calls that read the slot back
constexpr UINT kMapMax = 128;
// Originals of views cloned on the fly, and of those that could not be (referenced: their address stays theirs).
std::vector<IUnknown*> g_lazyRefs;
std::unordered_set<void*> g_lazyFailed;     // views that could not be cloned (logged once)
std::vector<std::pair<void*, bool>> g_fixCallers;  // logged callers of the bind fix (caller, to the clone)

// MVR gate B17 (clones.h): two-slice arrays in place of engine textures. A field written: the engine's value and ours
// (the field holds one reference of ours, released when the engine's value goes back).
struct ArrField {
    uint8_t* obj = nullptr;  // texture object, or the render target object (rt)
    uint8_t* addr = nullptr;
    void* old = nullptr;
    void* now = nullptr;
    bool rt = false;
};
struct ArrRec {
    uint8_t* obj = nullptr;          // the texture object
    ID3D11Resource* old = nullptr;   // the engine's texture (one reference ours: its address stays its own)
    ID3D11Texture2D* arr = nullptr;  // ours
    std::vector<ArrField> fields;
    std::vector<IUnknown*> refs;     // ours: views on the array, the engine's views of the texture (pinned)
    std::vector<void*> keys;         // its entries in g_arrView
    double mb = 0;
    bool outerSlice = false;         // B20 K5: outer's clone is its slice 0 (corner), focus's slices 1 and 2
    bool scratch = false;            // WantFourSlices with ownClones: focus's clones are textures of their own
};
constexpr int kMaxArrays = 16;
std::vector<ArrRec> g_arrs;
std::unordered_map<void*, void*> g_arrView;       // engine view of a replaced texture -> the same view on the array
std::unordered_map<void*, ID3D11Texture2D*> g_arrRes;  // replaced engine texture -> its array
// Views seen that are not of a replaced texture (nearly every bound view), direct-mapped by address: one compare per
// bound view while arrays exist. Cleared when the arrays change.
constexpr size_t kPlainCache = 4096;
std::atomic<void*> g_arrPlain[kPlainCache] = {};  // cleared per address by ViewMade on any thread
void ClearPlain();
struct ArrWant {
    ID3D11Resource* res;  // only compared
    UINT slices;
    bool outerSlice;      // B20 K5
    bool scratch = false;
};
std::vector<ArrWant> g_arrWant;  // asked for since the last frame start
std::atomic<ID3D11Resource*> g_arrList[kMaxArrays] = {};  // the arrays, for IsArray on any thread
std::atomic<ID3D11Resource*> g_scratchList[kMaxArrays] = {};  // of them the scratch ones (IsScratchArray)
std::atomic<bool> g_arrOn{false};
std::atomic<uint64_t> g_arrCopies{0}, g_arrCopiesTot{0};  // CopyResource with an array turned into slice 0 copies
std::vector<void*> g_arrCallers;                  // logged callers of a replaced texture's own views
std::vector<void*> g_sliceResCallers;             // B12 step 5: logged callers of a slice clone as a resource
uint64_t g_sliceRes = 0, g_sliceResTot = 0;
// B20 K5: resolves of a slice clone's array turned into its group's slice (the corner through a texture of the slice's
// size when smaller), and those without that texture (left to the driver as the game asked).
uint64_t g_sliceResolves = 0, g_sliceResolvesTot = 0, g_sliceResolveFails = 0;
uint64_t g_sliceCopies = 0, g_sliceCopiesTot = 0;  // B20 K5b: copies of such arrays sent to the group's slice
// B20 K5b with DLSS SR: the focus scene clones that are three-slice arrays (lock-free checks of the copy hooks), and
// arrays asked for since the last frame start (the clones are made again then).
std::atomic<ID3D11Resource*> g_sceneArrList[kMaxArrays] = {};
std::atomic<bool> g_sceneArrOn{false};
bool g_sceneWantPending = false;
void PublishSceneArrayLocked(ID3D11Resource* r) {
    for (auto& p : g_sceneArrList)
        if (!p.load(std::memory_order_relaxed)) {
            p.store(r, std::memory_order_relaxed);
            g_sceneArrOn = true;
            return;
        }
}
void UnpublishSceneArrayLocked(ID3D11Resource* r) {
    for (auto& p : g_sceneArrList)
        if (p.load(std::memory_order_relaxed) == r) p.store(nullptr, std::memory_order_relaxed);
}
std::vector<ID3D11Texture2D*> g_resolveTmp;  // textures of a slice's size for them (single-sample; dropped with the clones)
// Outer R's own copies (clones.h WantRight), by the texture outer L uses in their place: the engine's, an array of ours or
// outer's clone. slice: the copy is that slice of the array itself.
struct RightRec {
    ID3D11Texture2D* tex = nullptr;
    UINT slice = 0;
    uint32_t w = 0, h = 0;  // outer's part of it
};
std::unordered_map<ID3D11Resource*, RightRec> g_rights;
std::unordered_map<ID3D11Resource*, ID3D11Resource*> g_rightBase;  // a copy with a texture of its own -> the texture
std::unordered_map<void*, void*> g_rightFwd, g_rightBack;          // views: the shared texture's <-> the copy's
std::vector<IUnknown*> g_rightRefs;                                // both sides of g_rightFwd
std::vector<ID3D11Resource*> g_rightWant;                          // only compared
std::atomic<bool> g_right{false};                                  // outer R's copies are in (SetRight)
int g_rightLogs = 0;
uint64_t g_rightIns = 0, g_rightInsTot = 0;
int g_arrLogs = 0;
uint64_t g_arrMade = 0;                            // arrays made in this process

void ClearPlain() {
    for (auto& p : g_arrPlain) p.store(nullptr, std::memory_order_relaxed);
    MapsChanged();
}

// ---------------------------------------------------------------- helpers

void Fail(const char* where, unsigned long code);

// Runs f under SEH; a fault fails clones for the session and puts the originals back.
template <class F>
void Protect(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Fail(where, code);
    }
}

bool IsD3D(const void* p) {
    uintptr_t vt = 0;
    return p && g_d3dLo && hooks::TryRead(p, &vt, 8) && vt >= g_d3dLo && vt < g_d3dHi;
}

// module+0xRVA of a code address.
std::string Where(const void* p) {
    HMODULE mod = nullptr;
    char buf[160];
    if (p && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)p, &mod)) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(mod, path, MAX_PATH);
        snprintf(buf, sizeof(buf), "%s+0x%llX", Narrow(fs::path(path).filename().wstring()).c_str(),
                 (unsigned long long)((uintptr_t)p - (uintptr_t)mod));
    } else {
        snprintf(buf, sizeof(buf), "%p", p);
    }
    return buf;
}

// Engine string (char*) at obj+off, printable, empty when unreadable.
void ReadName(const uint8_t* obj, size_t off, char (&out)[64]) {
    out[0] = 0;
    const char* s = nullptr;
    if (!hooks::TryRead(obj + off, &s, 8) || !s) return;
    char buf[64] = {};
    size_t n = 0;
    for (; n + 1 < sizeof(buf); ++n) {
        char ch = 0;
        if (!hooks::TryRead(s + n, &ch, 1) || !ch) break;
        buf[n] = (ch >= 0x20 && ch < 0x7f) ? ch : '?';
    }
    buf[n] = 0;
    memcpy(out, buf, sizeof(out));
}

uint32_t Scaled(uint32_t size, int d, bool up) { return std::max(1u, up ? (size + d - 1) / d : size / d); }

// The smallest fraction of the game's render size that is listed: the bloom chain goes down to 1/32 (a level not
// cloned keeps the larger view's image in its top left corner, read whole by the level above it).
constexpr int kMaxFrac = 32;

// The game's render size divided by 1, 2, 4 ... kMaxFrac (rounded down or up per axis), or d = 0.
Frac FractionOf(uint32_t w, uint32_t h) {
    Frac f;
    if (!g_gameW || !g_gameH) return f;
    for (int d = 1; d <= kMaxFrac; d *= 2) {
        const uint32_t fw = g_gameW / d, cw = Scaled(g_gameW, d, true), fh = g_gameH / d, ch = Scaled(g_gameH, d, true);
        if ((w == fw || w == cw) && (h == fh || h == ch)) {
            f.d = d;
            f.upW = w != fw;
            f.upH = h != fh;
            return f;
        }
    }
    return f;
}

// (w, h) is (fromW, fromH) / d for some d (rounded either way): the same fraction of (toW, toH).
bool MapSize(uint32_t fromW, uint32_t fromH, uint32_t toW, uint32_t toH, float w, float h, float& ow, float& oh) {
    for (int d = 1; d <= kMaxFrac; d *= 2) {
        bool okW = false, okH = false;
        for (bool up : {false, true}) {
            if (!okW && w == (float)Scaled(fromW, d, up)) {
                okW = true;
                ow = (float)Scaled(toW, d, up);
            }
            if (!okH && h == (float)Scaled(fromH, d, up)) {
                okH = true;
                oh = (float)Scaled(toH, d, up);
            }
        }
        if (okW && okH) return true;
    }
    return false;
}

UINT MaxMips(uint32_t w, uint32_t h) {
    UINT n = 1;
    for (uint32_t s = std::max(w, h); s > 1; s >>= 1) ++n;
    return n;
}

uint32_t BitsPerPixel(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 128;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return 64;
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: return 16;
        case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM: return 8;
        default: return 32;
    }
}

double Megabytes(const D3D11_TEXTURE2D_DESC& d) {
    double px = 0;
    for (UINT m = 0; m < std::max(1u, d.MipLevels); ++m)
        px += (double)std::max(1u, d.Width >> m) * std::max(1u, d.Height >> m);
    return px * d.ArraySize * std::max(1u, d.SampleDesc.Count) * BitsPerPixel(d.Format) / 8.0 / (1024.0 * 1024.0);
}

D3D11_TEXTURE2D_DESC DescOf(ID3D11Texture2D* t);
// A clone's or twin's own memory (a slice of the engine's array has none).
double CloneMb(const Tex& t, ID3D11Texture2D* c);

D3D11_TEXTURE2D_DESC DescOf(ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    return d;
}
// B20 K5: a resource's (zero for one that is not a 2D texture).
D3D11_TEXTURE2D_DESC DescOfRes(ID3D11Resource* r) {
    D3D11_TEXTURE2D_DESC d{};
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) && t) {
        t->GetDesc(&d);
        t->Release();
    }
    return d;
}

// The resource of a D3D11 view (referenced), or null.
ID3D11Resource* ViewResource(void* v) {
    if (!IsD3D(v)) return nullptr;
    ID3D11View* view = nullptr;
    if (FAILED(static_cast<IUnknown*>(v)->QueryInterface(__uuidof(ID3D11View), (void**)&view)) || !view) return nullptr;
    ID3D11Resource* r = nullptr;
    view->GetResource(&r);
    view->Release();
    return r;
}

const char* TexName(const Tex& t) { return t.name[0] ? t.name : "(no name)"; }

bool ReadField(const Entry& e, uint64_t& v) {
    v = 0;
    return hooks::TryRead(e.addr, &v, e.bytes);
}
void WriteField(const Entry& e, uint64_t v) { memcpy(e.addr, &v, e.bytes); }

// The twin slot of a focus set (0 Focus, 1 FocusScene; -1 other sets).
int TwinSlot(Set s) { return s == Focus ? 0 : s == FocusScene ? 1 : -1; }
// The twin slot of t's focus clone `clone` (-1: not one of t's focus clones).
int TwinSlotOf(const Tex& t, const void* clone) {
    if (!clone) return -1;
    if (clone == (const void*)t.clone[FocusScene]) return 1;
    if (clone == (const void*)t.clone[Focus]) return 0;
    return -1;
}
// B20 K4: the twin slot focus's work of this frame uses for t: its scene clone while DLSS SR runs (when it has one),
// else its focus clone (also an identity one); -1 without either.
int FocusTwinSlotLocked(const Tex& t) {
    if (g_sr && g_srActive && t.clone[FocusScene]) return 1;
    return t.clone[Focus] ? 0 : -1;
}
// The eye whose focus clones a swap of `set` puts in (twins for eye 1).
int SwapEyeOf(Set set) { return KindOf(set) == Focus ? g_eye : 0; }

// A focus clone texture or view, or its twin for eye 1 when it has one.
void* ForEye(void* p, int eye) {
    if (eye != 1 || !p) return p;
    auto it = g_twin.find(p);
    return it == g_twin.end() ? p : it->second;
}
// The value an entry holds while its set is in for `eye` (pointers only: sizes are the same for the twin).
uint64_t CloneValue(const Entry& e, int eye) {
    return e.bytes == 8 ? (uint64_t)ForEye((void*)e.clone, eye) : e.clone;
}

// ---------------------------------------------------------------- object lists

void RegisterTexLocked(uint8_t* obj) {
    if (g_tex.count(obj)) return;
    void* res = nullptr;
    if (!hooks::TryRead(obj + kTexRes, &res, 8) || !IsD3D(res)) return;
    ID3D11Texture2D* t = nullptr;
    if (FAILED(static_cast<IUnknown*>(res)->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) || !t) return;
    const D3D11_TEXTURE2D_DESC d = DescOf(t);
    t->Release();
    const Frac fr = FractionOf(d.Width, d.Height);
    if (!fr.d || d.Usage != D3D11_USAGE_DEFAULT) return;
    Tex x;
    x.obj = obj;
    x.res = static_cast<ID3D11Resource*>(res);
    x.desc = d;
    x.fr = fr;
    ReadName(obj, kTexName, x.name);
    uint16_t wh[2] = {};
    x.sizeField = hooks::TryRead(obj + kTexSize, wh, 4) && wh[0] == d.Width && wh[1] == d.Height;
    if (!x.sizeField && !g_texSizeLogged) {
        g_texSizeLogged = true;
        Log("Clones: texture object %s has %u x %u at +0x68, not its D3D11 size %u x %u; such size fields stay as they "
            "are (logged once)",
            TexName(x), wh[0], wh[1], d.Width, d.Height);
    }
    g_byRes[x.res] = obj;
    g_tex[obj] = x;
    MapsChanged();
    g_dirty = true;
}

void RegisterRtLocked(uint8_t* obj) {
    if (g_rt.count(obj)) return;
    uint16_t wh[2] = {};
    if (!hooks::TryRead(obj + kRtSize, wh, 4)) return;
    const Frac fr = FractionOf(wh[0], wh[1]);
    if (!fr.d) return;
    Rt r;
    r.obj = obj;
    r.w = wh[0];
    r.h = wh[1];
    r.fr = fr;
    ReadName(obj, kRtName, r.name);
    g_rt[obj] = r;
    g_dirty = true;
}

void ProcessPendingLocked() {
    if (!g_gameW || !g_d3dLo || g_pending.empty()) return;
    // Textures first: a render target's textures are created inside its constructor.
    for (auto& [obj, rt] : g_pending)
        if (!rt) RegisterTexLocked(obj);
    for (auto& [obj, rt] : g_pending)
        if (rt) RegisterRtLocked(obj);
    g_pending.clear();
}

// Puts the originals back into one object's fields (it is being destroyed while its clones are in).
void RestoreObjectLocked(uint8_t* obj) {
    for (const Entry& e : g_set[g_cur].entries) {
        if (e.obj != obj) continue;
        uint64_t cur = 0;
        if (ReadField(e, cur) && cur == CloneValue(e, g_swapEye)) WriteField(e, e.orig);
    }
}

void DestroyArraysOfLocked(uint8_t* obj, bool rt);
void DropRightsLocked();

void DestroyLocked(uint8_t* obj, bool rt) {
    g_pending.erase(obj);
    if (g_swapped) RestoreObjectLocked(obj);
    if (auto it = g_tex.find(obj); !rt && it != g_tex.end()) {  // outer R's copy of it goes too
        bool copied = g_rights.count(it->second.res) != 0;
        for (ID3D11Texture2D* c : it->second.clone) copied = copied || (c && g_rights.count(c));
        if (copied) DropRightsLocked();
    }
    DestroyArraysOfLocked(obj, rt);  // B17: then the engine's own texture and views
    bool listed = false;
    for (SetState& s : g_set) {
        const size_t before = s.entries.size();
        s.entries.erase(std::remove_if(s.entries.begin(), s.entries.end(), [&](const Entry& e) { return e.obj == obj; }),
                        s.entries.end());
        listed |= before != s.entries.size();
    }
    if (rt) {
        listed |= g_rt.erase(obj) > 0;
    } else if (auto it = g_tex.find(obj); it != g_tex.end()) {
        g_byRes.erase(it->second.res);
        for (ID3D11Texture2D*& c : it->second.clone) {
            if (!c) continue;
            g_byClone.erase(c);
            UnpublishSceneArrayLocked(c);  // B20 K5b
            g_grave.push_back(c);
            c = nullptr;
        }
        for (ID3D11Texture2D*& tw : it->second.twin) {  // its views stay in g_twin until the list is dropped
            if (!tw) continue;
            g_byClone.erase(tw);
            g_grave.push_back(tw);
            tw = nullptr;
        }
        g_tex.erase(it);
        listed = true;
    }
    if (listed) g_dirty = true;
}

// ---------------------------------------------------------------- clones

void DropSetLocked(SetState& s) {
    s.entries.clear();
    s.fwd.clear();
    s.back.clear();
    s.targets.clear();
    s.proofLeft = 0;
}

std::atomic<uint32_t> g_cloneGen{0};  // Generation(): the clones dropped this many times
std::atomic<uint32_t> g_rightGen{0};  // RightGeneration(): outer R's copies dropped this many times

void DropRightsLocked() {
    if (g_right.exchange(false)) StateChanged();
    g_rightWant.clear();
    if (g_rights.empty()) return;
    g_rightGen.fetch_add(1, std::memory_order_relaxed);
    // The copies' views are released: a view made later at the same address is not one of them (viewport check).
    for (SetState& s : g_set)
        for (const auto& [view, shared] : g_rightBack) s.targets.erase(view);
    for (IUnknown* u : g_rightRefs) g_grave.push_back(u);
    g_rightRefs.clear();
    for (auto& [base, r] : g_rights) g_grave.push_back(r.tex);
    g_rights.clear();
    g_rightBase.clear();
    g_rightFwd.clear();
    g_rightBack.clear();
    MapsChanged();
}

void DropClonesLocked() {
    DropRightsLocked();
    g_cloneGen.fetch_add(1, std::memory_order_relaxed);
    for (IUnknown* u : g_owned) g_grave.push_back(u);
    g_owned.clear();
    for (auto& [obj, t] : g_tex) {
        for (int s = 0; s < kSets; ++s) {
            if (t.clone[s]) g_grave.push_back(t.clone[s]);
            t.clone[s] = nullptr;
            t.views[s] = 0;
        }
        for (int k = 0; k < 2; ++k) {
            if (t.twin[k]) g_grave.push_back(t.twin[k]);
            t.twin[k] = nullptr;
            t.twinWanted[k] = false;
        }
        t.slice = 0;
        t.sw = t.sh = 0;
        t.oslice = false;
        t.osw = t.osh = 0;
        t.sslice = false;
    }
    for (auto& p : g_sceneArrList) p.store(nullptr, std::memory_order_relaxed);  // B20 K5b
    g_sceneArrOn = false;
    for (auto& [obj, r] : g_rt)
        for (int& v : r.views) v = 0;
    g_byClone.clear();
    g_twin.clear();
    g_twinPending = false;
    for (SetState& s : g_set) DropSetLocked(s);
    for (IUnknown* u : g_lazyRefs) g_grave.push_back(u);
    g_lazyRefs.clear();
    g_lazyFailed.clear();
    for (ID3D11Texture2D* t : g_resolveTmp) g_grave.push_back(t);  // B20 K5
    g_resolveTmp.clear();
    g_outerDrawn = false;
    SetLive(LiveOff);
}

bool AnyWanted() {
    for (const SetState& s : g_set)
        if (s.wanted) return true;
    return false;
}

// "outer and focus scene" etc.: the sets that want clones.
std::string WantedSetsText() {
    std::string out;
    int n = 0, left = 0;
    for (const SetState& s : g_set) left += s.wanted ? 1 : 0;
    for (int i = 0; i < kSets; ++i) {
        if (!g_set[i].wanted) continue;
        --left;
        if (n++) out += left ? ", " : " and ";
        out += kSetNames[i];
    }
    return out;
}

// A changed list: no clones until the groups were watched again.
void ResetLocked(const char* why) {
    DropClonesLocked();
    for (auto& [obj, t] : g_tex) {
        for (int k = 0; k < 2; ++k) t.read[k] = t.written[k] = t.scene[k] = t.post[k] = t.taaOut[k] = false;
        t.otherW = false;
    }
    for (SetState& s : g_set) {
        s.failed = false;
        s.learned = 0;
        s.changedLogged = false;
    }
    g_learnSkipped[0] = g_learnSkipped[1] = 0;
    g_missed = 0;
    g_otherWritten.clear();
    g_otherLines.clear();
    g_otherCount[0] = g_otherCount[1] = 0;
    if (g_failed) return;
    if (!AnyWanted()) {
        if (g_phase != NotNeeded)
            Log("Clones: not needed: outer and focus both want the game's render size %u x %u", g_gameW, g_gameH);
        g_phase = NotNeeded;
        return;
    }
    g_phase = Learning;
    ++g_c.lists;
    if (g_resetLogs < kMaxResetLogs) {
        ++g_resetLogs;
        Log("Clones: %s: %zu textures and %zu render targets in the game's render size %u x %u (or 1/2 ... 1/32); "
            "watching which ones outer and focus write (%d groups each); clones for %s%s",
            why, g_tex.size(), g_rt.size(), g_gameW, g_gameH, kLearnGroups, WantedSetsText().c_str(),
            g_resetLogs == kMaxResetLogs ? " (further list changes only counted)" : "");
    }
}

// Issue #10: the same list watched again after a group with clones bound a target the learning missed. What was seen
// stays (the missed textures count as written), so each time at least one more texture is known and this ends.
void RelearnLocked() {
    DropClonesLocked();
    for (SetState& s : g_set) {
        s.failed = false;
        s.learned = 0;
        s.changedLogged = false;
    }
    g_learnSkipped[0] = g_learnSkipped[1] = 0;
    g_phase = Learning;
    ++g_c.lists;
    ++g_c.relearns;
    if (g_resetLogs < kMaxResetLogs) {
        ++g_resetLogs;
        Log("Clones: %d listed textures that neither outer nor focus wrote while learning were bound as targets in "
            "groups with clones (first: %s); clones dropped, watching the groups again (%d groups each, what was seen "
            "stays)%s",
            g_missed, g_missedWhat, kLearnGroups,
            g_resetLogs == kMaxResetLogs ? " (further list changes only counted)" : "");
    }
    g_missed = 0;
}

uint32_t MipSize(uint32_t s, UINT mip) { return std::max(1u, s >> std::min(mip, 31u)); }

// B20 K5a: the array slices a target or shader view sees (1 for a view without slices).
UINT SlicesOfView(void* v) {
    IUnknown* u = static_cast<IUnknown*>(v);
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT n = 1;
    if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11RenderTargetView), (void**)&rtv)) && rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        rtv->GetDesc(&d);
        rtv->Release();
        if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) n = d.Texture2DArray.ArraySize;
        if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY) n = d.Texture2DMSArray.ArraySize;
    } else if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11DepthStencilView), (void**)&dsv)) && dsv) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        dsv->GetDesc(&d);
        dsv->Release();
        if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) n = d.Texture2DArray.ArraySize;
        if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY) n = d.Texture2DMSArray.ArraySize;
    } else if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11ShaderResourceView), (void**)&srv)) && srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        srv->GetDesc(&d);
        srv->Release();
        if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) n = d.Texture2DArray.ArraySize;
        if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY) n = d.Texture2DMSArray.ArraySize;
    }
    return n;
}

// B12 step 5: a view description turned into one of slice `slice` alone (a 2D or 2D multisample view, or an array
// view of them). False: a kind without slices.
bool OneSlice(D3D11_SHADER_RESOURCE_VIEW_DESC& d, UINT slice) {
    switch (d.ViewDimension) {
    case D3D11_SRV_DIMENSION_TEXTURE2D: {
        const D3D11_TEX2D_SRV t = d.Texture2D;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {t.MostDetailedMip, t.MipLevels, slice, 1};
        return true;
    }
    case D3D11_SRV_DIMENSION_TEXTURE2DARRAY: d.Texture2DArray.FirstArraySlice = slice; d.Texture2DArray.ArraySize = 1; return true;
    case D3D11_SRV_DIMENSION_TEXTURE2DMS: d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY; d.Texture2DMSArray = {slice, 1}; return true;
    case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY: d.Texture2DMSArray = {slice, 1}; return true;
    default: return false;
    }
}
bool OneSlice(D3D11_RENDER_TARGET_VIEW_DESC& d, UINT slice) {
    switch (d.ViewDimension) {
    case D3D11_RTV_DIMENSION_TEXTURE2D: {
        const UINT mip = d.Texture2D.MipSlice;
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {mip, slice, 1};
        return true;
    }
    case D3D11_RTV_DIMENSION_TEXTURE2DARRAY: d.Texture2DArray.FirstArraySlice = slice; d.Texture2DArray.ArraySize = 1; return true;
    case D3D11_RTV_DIMENSION_TEXTURE2DMS: d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY; d.Texture2DMSArray = {slice, 1}; return true;
    case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY: d.Texture2DMSArray = {slice, 1}; return true;
    default: return false;
    }
}
bool OneSlice(D3D11_DEPTH_STENCIL_VIEW_DESC& d, UINT slice) {
    switch (d.ViewDimension) {
    case D3D11_DSV_DIMENSION_TEXTURE2D: {
        const UINT mip = d.Texture2D.MipSlice;
        d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {mip, slice, 1};
        return true;
    }
    case D3D11_DSV_DIMENSION_TEXTURE2DARRAY: d.Texture2DArray.FirstArraySlice = slice; d.Texture2DArray.ArraySize = 1; return true;
    case D3D11_DSV_DIMENSION_TEXTURE2DMS: d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY; d.Texture2DMSArray = {slice, 1}; return true;
    case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY: d.Texture2DMSArray = {slice, 1}; return true;
    default: return false;
    }
}
bool OneSlice(D3D11_UNORDERED_ACCESS_VIEW_DESC& d, UINT slice) {
    switch (d.ViewDimension) {
    case D3D11_UAV_DIMENSION_TEXTURE2D: {
        const UINT mip = d.Texture2D.MipSlice;
        d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {mip, slice, 1};
        return true;
    }
    case D3D11_UAV_DIMENSION_TEXTURE2DARRAY: d.Texture2DArray.FirstArraySlice = slice; d.Texture2DArray.ArraySize = 1; return true;
    default: return false;
    }
}

// The first array slice a target or shader view sees (0 for a view without slices).
UINT FirstSliceOf(void* v) {
    IUnknown* u = static_cast<IUnknown*>(v);
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    UINT n = 0;
    if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11ShaderResourceView), (void**)&srv)) && srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        srv->GetDesc(&d);
        srv->Release();
        if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) n = d.Texture2DArray.FirstArraySlice;
        if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY) n = d.Texture2DMSArray.FirstArraySlice;
    } else if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11RenderTargetView), (void**)&rtv)) && rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        rtv->GetDesc(&d);
        rtv->Release();
        if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) n = d.Texture2DArray.FirstArraySlice;
        if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY) n = d.Texture2DMSArray.FirstArraySlice;
    } else if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11DepthStencilView), (void**)&dsv)) && dsv) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        dsv->GetDesc(&d);
        dsv->Release();
        if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) n = d.Texture2DArray.FirstArraySlice;
        if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY) n = d.Texture2DMSArray.FirstArraySlice;
    } else if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11UnorderedAccessView), (void**)&uav)) && uav) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        uav->GetDesc(&d);
        uav->Release();
        if (d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2DARRAY) n = d.Texture2DArray.FirstArraySlice;
    }
    return n;
}

// A view with v's description on `tex` (the caller owns it), or null with the result in *hrOut. `mip`: a target
// view's mip, else -1. `slice` > 0 (B12 step 5): the view sees that slice of the array `tex` alone.
IUnknown* ViewLike(ID3D11Device* dev, void* v, ID3D11Texture2D* tex, int& mip, HRESULT* hrOut, UINT slice = 0) {
    IUnknown* u = static_cast<IUnknown*>(v);
    IUnknown* out = nullptr;
    HRESULT hr = E_NOINTERFACE;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    mip = -1;
    if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11ShaderResourceView), (void**)&srv)) && srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        srv->GetDesc(&d);
        srv->Release();
        hr = slice && !OneSlice(d, slice) ? E_INVALIDARG
                                          : dev->CreateShaderResourceView(tex, &d, (ID3D11ShaderResourceView**)&out);
    } else if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11RenderTargetView), (void**)&rtv)) && rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        rtv->GetDesc(&d);
        rtv->Release();
        mip = d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D        ? (int)d.Texture2D.MipSlice
              : d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? (int)d.Texture2DArray.MipSlice
                                                                      : 0;
        hr = slice && !OneSlice(d, slice) ? E_INVALIDARG
                                          : dev->CreateRenderTargetView(tex, &d, (ID3D11RenderTargetView**)&out);
    } else if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11DepthStencilView), (void**)&dsv)) && dsv) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        dsv->GetDesc(&d);
        dsv->Release();
        mip = d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D        ? (int)d.Texture2D.MipSlice
              : d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY ? (int)d.Texture2DArray.MipSlice
                                                                      : 0;
        hr = slice && !OneSlice(d, slice) ? E_INVALIDARG
                                          : dev->CreateDepthStencilView(tex, &d, (ID3D11DepthStencilView**)&out);
    } else if (SUCCEEDED(u->QueryInterface(__uuidof(ID3D11UnorderedAccessView), (void**)&uav)) && uav) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        uav->GetDesc(&d);
        uav->Release();
        hr = slice && !OneSlice(d, slice) ? E_INVALIDARG
                                          : dev->CreateUnorderedAccessView(tex, &d, (ID3D11UnorderedAccessView**)&out);
    }
    if (FAILED(hr)) out = nullptr;
    if (!out && SUCCEEDED(hr)) hr = E_FAIL;
    *hrOut = hr;
    return out;
}

// A view with v's description on `clone` (owned in g_owned), or null (logged). `mip`: a target view's mip, else -1.
// `slice` > 0: a slice clone's view (B12 step 5).
IUnknown* MakeViewLocked(ID3D11Device* dev, void* v, ID3D11Texture2D* clone, const Tex& t, int& mip, UINT slice = 0) {
    HRESULT hr = S_OK;
    IUnknown* out = ViewLike(dev, v, clone, mip, &hr, slice);
    if (!out) {
        const D3D11_TEXTURE2D_DESC cd = DescOf(clone);
        Log("Clones: cannot clone view %p of %s on its %u x %u clone with %u mips (slice %u, 0x%08lX)", v, TexName(t),
            cd.Width, cd.Height, cd.MipLevels, slice, (unsigned long)hr);
        return nullptr;
    }
    g_owned.push_back(out);
    return out;
}

Set SetOf(const SetState& s) { return (Set)(&s - g_set); }

// B12 step 5: the slice a view of set si's `clone` sees: t's slice for focus's clone, the next one for the twin, 0 for
// a clone of its own (B20 K5: and for outer's slice clone, slice 0 like the engine's own views).
UINT SliceOfLocked(const Tex& t, Set si, ID3D11Texture2D* clone, bool twin) {
    // B20 K5b with DLSS SR: the focus scene clone's own array (the twin is the same array).
    if (si == FocusScene && t.sslice && clone && clone == t.clone[FocusScene]) return twin ? 2u : 1u;
    if (KindOf(si) != Focus || !t.slice || (ID3D11Resource*)clone != t.res) return 0;
    return (UINT)(twin ? t.twinSlice : t.slice);
}

// A view of `clone` made for the engine's view v: noted as v's translation back, and with its sizes for the viewport
// check when it is a target view.
void NoteViewLocked(SetState& s, void* v, IUnknown* out, ID3D11Texture2D* clone, const Tex& t, int mip) {
    s.back[out] = v;
    MapsChanged();
    if (mip >= 0) {
        D3D11_TEXTURE2D_DESC cd = DescOf(clone);
        if ((ID3D11Resource*)clone == t.res) {
            if (KindOf(SetOf(s)) == Focus && t.slice) {  // B12 step 5: the corner of a slice in focus's size
                cd.Width = t.sw;
                cd.Height = t.sh;
            } else if (KindOf(SetOf(s)) == Outer && t.oslice) {  // B20 K5: slice 0's corner in outer's size
                cd.Width = t.osw;
                cd.Height = t.osh;
            }
        }
        Target& tg = s.targets[out];
        tg = {MipSize(cd.Width, mip), MipSize(cd.Height, mip), MipSize(t.desc.Width, mip), MipSize(t.desc.Height, mip)};
        memcpy(tg.name, t.name, sizeof(tg.name));
        tg.ltFull = t.ltFull && KindOf(SetOf(s)) == Focus;
    }
}

// A clone of view v (the same description) on set s's clone texture; reused when v appears twice. Render target and
// depth views are noted with their sizes for the viewport check.
void* CloneViewLocked(SetState& s, ID3D11Device* dev, void* v, ID3D11Texture2D* clone, const Tex& t) {
    if (auto it = s.fwd.find(v); it != s.fwd.end()) return it->second;
    int mip = -1;
    IUnknown* out = MakeViewLocked(dev, v, clone, t, mip, SliceOfLocked(t, SetOf(s), clone, false));
    if (!out) return nullptr;
    s.fwd[v] = out;
    NoteViewLocked(s, v, out, clone, t, mip);  // MapsChanged
    return out;
}

// Focus R's view of t's twin in slot k for the engine's view v whose focus clone view is cv (a view of set `set`);
// reused. Null on failure.
void* TwinViewLocked(ID3D11Device* dev, void* v, void* cv, const Tex& t, int k, Set set) {
    if (auto it = g_twin.find(cv); it != g_twin.end()) return it->second;
    if (k < 0 || !t.twin[k]) return nullptr;
    int mip = -1;
    IUnknown* out = MakeViewLocked(dev, v, t.twin[k], t, mip, SliceOfLocked(t, k ? FocusScene : Focus, t.twin[k], true));
    if (!out) return nullptr;
    g_twin[cv] = out;
    NoteViewLocked(g_set[set], v, out, t.twin[k], t, mip);  // MapsChanged
    return out;
}

void AddEntry(SetState& s, uint8_t* obj, void* addr, int bytes, uint64_t orig, uint64_t clone) {
    s.entries.push_back({obj, (uint8_t*)addr, bytes, orig, clone});
}

uint64_t PackSize(uint32_t w, uint32_t h) { return (uint64_t)(w & 0xffff) | ((uint64_t)(h & 0xffff) << 16); }

// Outer keeps a texture focus reads but does not write: focus needs outer's data in it.
bool KeptForFocus(const Tex& t) { return t.read[Focus] && !t.written[Focus]; }

// Focus's clone of t is at the game's size: t is a target of focus's live track map only.
bool LtFullWanted(const Tex& t) { return g_ltFull && t.ltW && !t.otherW && t.desc.SampleDesc.Count == 1; }

bool CloneWanted(const Tex& t, Set s) {
    const Set k = KindOf(s);
    if (s >= OuterScene)  // DLSS SR: only the scene phase renders at the render size
        return g_sr && t.scene[k] && !t.taaOut[k] && !(k == Outer && KeptForFocus(t));
    return t.written[k] && !(k == Outer && KeptForFocus(t));
}
// DLSS SR: a scene clone of kind k whose contents the passes after the TAA resolve need in the view size.
bool Carried(const Tex& t, Set k) {
    return g_sr && t.scene[k] && t.post[k] && !t.taaOut[k] && t.clone[SceneOf(k)];
}
// The texture set s holds in t's place: its own clone, or for a scene set the kind's post clone of a texture without
// a scene clone (shared: the view-size targets, such as the TAA history, stay in place through the whole group).
ID3D11Texture2D* UseOf(const Tex& t, Set s) {
    if (t.clone[s]) return t.clone[s];
    return s >= OuterScene ? t.clone[KindOf(s)] : nullptr;
}
// Where a carried texture of kind k goes: its post set clone, else the original.
ID3D11Resource* CarryDest(const Tex& t, Set k) { return t.clone[k] ? (ID3D11Resource*)t.clone[k] : t.res; }

// Clones for the textures set s writes, entries for their fields and the render targets' view arrays and sizes.
// A new texture's memory may hold anything (NaN included). Passes that accumulate over frames (history) read their
// target before writing it and never recover from a NaN, so every clone starts at zero (run 2 of M7.4: the focus went
// black). Multisampled textures take no initial data; the engine clears them every frame.
struct Zeros {
    std::vector<uint8_t> mem;
    std::vector<D3D11_SUBRESOURCE_DATA> subs;
    // Initial data for d, or null when it cannot have any.
    const D3D11_SUBRESOURCE_DATA* For(const D3D11_TEXTURE2D_DESC& d) {
        if (d.SampleDesc.Count > 1) return nullptr;
        const size_t pitch = ((size_t)d.Width * BitsPerPixel(d.Format) + 7) / 8;
        const size_t bytes = pitch * d.Height;
        if (mem.size() < bytes) mem.assign(bytes, 0);
        subs.clear();
        for (UINT a = 0; a < d.ArraySize; ++a)
            for (UINT m = 0; m < d.MipLevels; ++m) {
                const size_t p = ((size_t)std::max(1u, d.Width >> m) * BitsPerPixel(d.Format) + 7) / 8;
                subs.push_back({mem.data(), (UINT)p, (UINT)(p * std::max(1u, d.Height >> m))});
            }
        return subs.data();
    }
};

// B12 step 5: t's texture is an array of ours with three slices (mvr_ms_slices) of one mip, at least d's size.
// `outer` (B20 K5): one whose slice 0 is outer's clone too (WantArray with outerSlice).
ID3D11Texture2D* SliceArrayLocked(const Tex& t, const D3D11_TEXTURE2D_DESC& d, bool outer = false) {
    for (const ArrRec& a : g_arrs) {
        if ((ID3D11Resource*)a.arr != t.res || a.scratch || (outer && !a.outerSlice)) continue;
        const D3D11_TEXTURE2D_DESC ad = DescOf(a.arr);
        if (ad.ArraySize >= 3 && ad.MipLevels == 1 && d.MipLevels == 1 && d.Width <= ad.Width && d.Height <= ad.Height &&
            d.Format == ad.Format && d.SampleDesc.Count == ad.SampleDesc.Count)
            return a.arr;
    }
    return nullptr;
}

bool DepthTypeless(DXGI_FORMAT f);  // below

double CloneMb(const Tex& t, ID3D11Texture2D* c) {
    // A slice of the engine's array (B12 step 5) or an identity clone (the engine's texture itself, B20 K4) has none.
    return !c || (ID3D11Resource*)c == t.res ? 0.0 : Megabytes(DescOf(c));
}

bool BuildSetLocked(ID3D11Device* dev, Set si, int& clones, double& mb) {
    SetState& s = g_set[si];
    bool ok = true;
    Zeros zeros;
    int zeroed = 0, notZeroed = 0, sliced = 0, identical = 0, outerSliced = 0, sceneSliced = 0;
    int sharedN = 0, ltFullN = 0;
    // B20 K4: focus at the game's size (wanted only for focus R's twins, UpdateWantedLocked): the identity set.
    const bool identity = si == Focus && s.w == g_gameW && s.h == g_gameH && !g_ownWanted;
    // Issue #10: without a clone in the game's size the set's size would go to the engine while it draws into the
    // engine's full-size targets (the image offset and scaled, the old contents around it): no clones for it then.
    if (!identity) {
        bool full = false;
        for (auto& [obj, t] : g_tex) full |= t.fr.d == 1 && CloneWanted(t, si);
        if (!full) {
            Log("Clones: %s writes none of the listed textures in the game's size %u x %u (learning saw only smaller "
                "ones written)",
                kSetNames[si], g_gameW, g_gameH);
            return false;
        }
    }
    for (auto& [obj, t] : g_tex) {
        // A scene set also holds the kind's post clones of the textures it does not clone (UseOf); the post sets are
        // built first.
        ID3D11Texture2D* shared = nullptr;
        if (!CloneWanted(t, si)) {
            if (si < OuterScene || !t.clone[KindOf(si)]) continue;
            shared = t.clone[KindOf(si)];
        }
        D3D11_TEXTURE2D_DESC d = t.desc;
        d.Width = Scaled(s.w, t.fr.d, t.fr.upW);
        d.Height = Scaled(s.h, t.fr.d, t.fr.upH);
        const bool ltFull = !shared && !identity && KindOf(si) == Focus && LtFullWanted(t);
        if (KindOf(si) == Focus) t.ltFull = ltFull;
        if (ltFull) {
            d.Width = t.desc.Width;
            d.Height = t.desc.Height;
            ++ltFullN;
        }
        if (shared) {
            const D3D11_TEXTURE2D_DESC sd = DescOf(shared);
            const bool fs = KindOf(si) == Focus && t.slice, os = KindOf(si) == Outer && t.oslice;  // B20 K5
            d.Width = fs ? t.sw : os ? t.osw : sd.Width;
            d.Height = fs ? t.sh : os ? t.osh : sd.Height;
        }
        d.MipLevels = std::min(std::max(1u, d.MipLevels), MaxMips(d.Width, d.Height));
        d.MiscFlags &= ~(UINT)(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                               D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
        // S1: a carried depth target the game only binds as depth (no shader view) gets one on its clone, so its contents
        // can be carried into the original (test 2: the right eye's windscreen was depth tested against stale depth).
        const Set k = KindOf(si);
        if (si >= OuterScene && t.scene[k] && t.post[k] && !t.taaOut[k] && (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
            DepthTypeless(d.Format))
            d.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* c = nullptr;
        HRESULT hr = S_OK;
        if (shared) {
            c = shared;
            ++sharedN;
        } else if (ID3D11Texture2D* arr = si == Focus ? SliceArrayLocked(t, d) : nullptr) {
            // B12 step 5: focus's clone is slice 1 of the array (the twin the last one), its corner in focus's size. B20 K5:
            // also at the game's size (before the identity set: the slice, not slice 0). The live track map's targets
            // (MVR's live track pass) at the game's size: the whole slice.
            c = arr;
            c->AddRef();  // the clone's reference, released like a clone of its own
            t.slice = 1;
            t.twinSlice = (int)DescOf(arr).ArraySize - 1;
            t.sw = d.Width;
            t.sh = d.Height;
            ++sliced;
        } else if (ID3D11Texture2D* oarr = si == Outer ? SliceArrayLocked(t, d, true) : nullptr) {
            // B20 K5: outer's clone is slice 0 of the array (the engine's views see it), its corner in outer's size.
            c = oarr;
            c->AddRef();
            t.oslice = true;
            t.osw = d.Width;
            t.osh = d.Height;
            ++outerSliced;
        } else if (identity) {
            // B20 K4: the engine's texture is focus's clone (its reference ours, released like a clone of its own).
            t.slice = 0;
            hr = t.res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&c);
            ++identical;
        } else {
            if (si == Focus) t.slice = 0;
            if (si == Outer) t.oslice = false;
            // B20 K5b with DLSS SR (WantSceneSlices): focus's scene clone as a three-slice array of ours.
            if (si == FocusScene) t.sslice = false;
            if (si == FocusScene && t.sceneSlicesWanted && d.MipLevels == 1 && d.SampleDesc.Count == 1 &&
                d.ArraySize == 1 && !(d.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)) {
                d.ArraySize = 3;
                t.sslice = true;
                ++sceneSliced;
            }
            const D3D11_SUBRESOURCE_DATA* init = zeros.For(d);
            hr = init ? dev->CreateTexture2D(&d, init, &c) : E_INVALIDARG;
            if (SUCCEEDED(hr) && c) {
                ++zeroed;
            } else {
                c = nullptr;
                hr = dev->CreateTexture2D(&d, nullptr, &c);
                ++notZeroed;
            }
        }
        if (FAILED(hr) || !c) {
            Log("Clones: cannot create the %s clone of %s (%u x %u fmt %d x%u, 0x%08lX)", kSetNames[si], TexName(t),
                d.Width, d.Height, (int)d.Format, d.SampleDesc.Count, (unsigned long)hr);
            ok = false;
            break;
        }
        if (!shared) {
            t.clone[si] = c;
            g_byClone[c] = obj;
            if (si == FocusScene && t.sslice) PublishSceneArrayLocked(c);  // B20 K5b
            MapsChanged();
            mb += (ID3D11Resource*)c == t.res ? 0.0 : Megabytes(d);  // a slice or identity clone: none of its own
            ++clones;
        }
        AddEntry(s, obj, obj + kTexRes, 8, (uint64_t)t.res, (uint64_t)c);
        if (t.sizeField)
            AddEntry(s, obj, obj + kTexSize, 4, PackSize(t.desc.Width, t.desc.Height), PackSize(d.Width, d.Height));
        for (size_t off = kTexRes + 8; off + 8 <= kTexEnd; off += 8) {
            if (off == kTexSize) continue;
            void* v = nullptr;
            if (!hooks::TryRead(obj + off, &v, 8)) continue;
            ID3D11Resource* r = ViewResource(v);
            if (!r) continue;
            const bool mine = r == t.res;
            r->Release();
            if (!mine) continue;
            void* cv = CloneViewLocked(s, dev, v, c, t);
            if (!cv) {
                ok = false;
                break;
            }
            AddEntry(s, obj, obj + off, 8, (uint64_t)v, (uint64_t)cv);
            ++t.views[si];
        }
        if (!ok) break;
    }
    int mixed = 0, ltRts = 0, ltMixed = 0;
    for (auto& [obj, rt] : g_rt) {
        if (!ok) break;
        int other = 0;  // views of listed textures without a clone for this set
        int own = 0, sharedViews = 0;  // scene set: views of its own clones and of the kind's post clones
        int full = 0;                  // views of game-size live track clones
        for (const RtArray& a : kRtArrays) {
            uint16_t count = 0;
            void** arr = nullptr;
            if (!hooks::TryRead(obj + a.countOff, &count, 2) || !hooks::TryRead(obj + a.off, &arr, 8) || !arr) continue;
            for (unsigned i = 0; i < std::min<unsigned>(count, kMaxRtViews) && ok; ++i) {
                void* v = nullptr;
                if (!hooks::TryRead(arr + i, &v, 8)) continue;
                ID3D11Resource* r = ViewResource(v);
                if (!r) continue;
                auto it = g_byRes.find(r);
                r->Release();
                if (it == g_byRes.end()) continue;
                const Tex& t = g_tex[it->second];
                ID3D11Texture2D* u = UseOf(t, si);
                if (!u) {
                    ++other;
                    continue;
                }
                ++(u == t.clone[si] ? own : sharedViews);
                if (u == t.clone[si] && t.ltFull && KindOf(si) == Focus) ++full;
                void* cv = CloneViewLocked(s, dev, v, u, t);
                if (!cv) {
                    ok = false;
                    break;
                }
                AddEntry(s, obj, arr + i, 8, (uint64_t)v, (uint64_t)cv);
                ++rt.views[si];
            }
        }
        if (rt.views[si]) {
            // A render target of shared post clones alone keeps the post set's size.
            const SetState& z = own || si < OuterScene ? s : g_set[KindOf(si)];
            // A target of the live track map alone keeps the game's size (all its views are of game-size clones).
            if (full && full == own + sharedViews)
                ++ltRts;
            else
                AddEntry(s, obj, obj + kRtSize, 4, PackSize(rt.w, rt.h),
                         PackSize(Scaled(z.w, rt.fr.d, rt.fr.upW), Scaled(z.h, rt.fr.d, rt.fr.upH)));
            if (full && full != own + sharedViews) ++ltMixed;
            if (other || (own && sharedViews)) ++mixed;
        }
    }
    if (mixed)
        Log("Clones: %d render targets have views of both cloned and shared textures for %s (sizes may not match)",
            mixed, kSetNames[si]);
    if (sharedN) Log("Clones: %s: %d textures use the %s clones", kSetNames[si], sharedN, kSetNames[KindOf(si)]);
    if (KindOf(si) == Focus) {
        int lt = 0, ltOther = 0;
        for (auto& [o, t] : g_tex) {
            lt += t.ltW ? 1 : 0;
            ltOther += t.ltW && t.otherW ? 1 : 0;
        }
        Log("Clones: %s: live track map at the game's size %s: %d of %d textures written by CLiveTrackRender (%d also "
            "written elsewhere in focus, kept at the set's size), %d render targets at the game's size, %d with other "
            "views too",
            kSetNames[si], g_ltFull ? "on" : "off", ltFullN, lt, ltOther, ltRts, ltMixed);
    }
    if (identical)
        Log("Clones: %s at the game's size: %d of its textures are their own clones (B20 K4: focus L draws into the "
            "engine's textures, focus R into twins of those outer's groups write for it)",
            kSetNames[si], identical);
    Log("Clones: %s: %d clones start at zero, %d without initial data (multisampled, or refused with it)%s%s%s",
        kSetNames[si], zeroed, notZeroed,
        sliced ? (", " + std::to_string(sliced) + " are slices of three-slice arrays (B12 step 5: no memory of "
                  "their own, focus L slice 1, focus R slice 2)").c_str()
               : "",
        outerSliced ? (", " + std::to_string(outerSliced) + " are slice 0 of three-slice arrays at the game's size "
                       "(B20 K5: no memory of their own, outer in the corner)").c_str()
                    : "",
        sceneSliced ? (", " + std::to_string(sceneSliced) + " are three-slice arrays (B20 K5b with DLSS SR: focus L "
                       "slice 1, focus R's twin slice 2, the MVR pass's scratch slice 0)").c_str()
                    : "");
    return ok;
}

void LogListLocked() {
    Log("Clones: outer watched in %d groups, focus in %d (not counted, nothing written in the game's size: outer %d, "
        "focus %d); %zu listed textures (O outer, F focus; r read, w written):",
        g_set[Outer].learned, g_set[Focus].learned, g_learnSkipped[Outer], g_learnSkipped[Focus], g_tex.size());
    std::vector<const Tex*> list;
    for (auto& [obj, t] : g_tex) list.push_back(&t);
    std::sort(list.begin(), list.end(), [](const Tex* a, const Tex* b) {
        const int wa = a->written[0] + a->written[1], wb = b->written[0] + b->written[1];
        if (wa != wb) return wa > wb;
        return strcmp(a->name, b->name) < 0;
    });
    auto role = [](bool r, bool w) { return w ? (r ? "rw" : "w ") : (r ? "r " : "- "); };
    for (const Tex* t : list) {
        char clones[192] = "";
        size_t n = 0;
        for (int s = 0; s < kSets; ++s)
            if (t->clone[s] && s == Focus && t->slice)
                n += snprintf(clones + n, sizeof(clones) - n, " -> %s %u x %u, slice %d of the array", kSetNames[s],
                              t->sw, t->sh, t->slice);
            else if (t->clone[s] && s == FocusScene && t->sslice) {  // B20 K5b with DLSS SR
                const D3D11_TEXTURE2D_DESC d = DescOf(t->clone[s]);
                n += snprintf(clones + n, sizeof(clones) - n, " -> %s %u x %u, slice 1 of a three-slice array",
                              kSetNames[s], d.Width, d.Height);
            } else if (t->clone[s] && s == Outer && t->oslice)  // B20 K5
                n += snprintf(clones + n, sizeof(clones) - n, " -> %s %u x %u, slice 0 of the array", kSetNames[s],
                              t->osw, t->osh);
            else if (t->clone[s] && (ID3D11Resource*)t->clone[s] == t->res)  // B20 K4: identity
                n += snprintf(clones + n, sizeof(clones) - n, " -> %s itself", kSetNames[s]);
            else if (t->clone[s]) {
                const D3D11_TEXTURE2D_DESC d = DescOf(t->clone[s]);
                n += snprintf(clones + n, sizeof(clones) - n, " -> %s %u x %u", kSetNames[s], d.Width, d.Height);
            }
        const bool kept = !g_stereo && (g_set[Outer].wanted || g_set[OuterScene].wanted) && t->written[Outer] &&
                          KeptForFocus(*t);
        char sr[128] = "";
        if (g_sr) {
            size_t m = 0;
            for (int k = 0; k < (g_stereo ? 1 : 2); ++k)
                m += snprintf(sr + m, sizeof(sr) - m, "  SR %s:%s%s%s%s", kSetNames[k], t->scene[k] ? " scene" : "",
                              t->post[k] ? " post" : "", t->taaOut[k] ? " TAA target" : "",
                              Carried(*t, (Set)k) ? " CARRIED" : "");
        }
        char line[512];
        snprintf(line, sizeof(line), "  %-40s %5u x %-5u (1/%d) fmt %3d x%u mips %u arr %u  O %s F %s%s%s%s", TexName(*t),
                 t->desc.Width, t->desc.Height, t->fr.d, (int)t->desc.Format, t->desc.SampleDesc.Count,
                 t->desc.MipLevels, t->desc.ArraySize, role(t->read[Outer], t->written[Outer]),
                 role(t->read[Focus], t->written[Focus]), clones, kept ? "  (kept for outer: focus reads it)" : "", sr);
        LogRaw(line);
    }
    if (!g_otherLines.empty()) {
        Log("Clones: %zu other targets written by outer or focus (not in the game's size, or not from the engine "
            "factory; up to %d per set listed):",
            g_otherWritten.size(), kMaxOtherLogs);
        for (const std::string& s : g_otherLines) LogRaw(s.c_str());
    }
}

void StartProofLocked(SetState& s) {
    s.proofLeft = s.entries.empty() ? 0 : kProofGroups;
    s.proofGroup = 0;
    s.cloneUses = s.leakReads = s.leakWrites = s.fixed = 0;
    memset(s.detail, 0, sizeof(s.detail));
    s.leakLogs = 0;
}

bool BuildLocked(ID3D11DeviceContext* imm) {
    ID3D11Device* dev = nullptr;
    imm->GetDevice(&dev);
    if (!dev) return false;
    int clones[kSets] = {};
    double mb[kSets] = {};
    for (int si = 0; si < kSets; ++si) {
        SetState& s = g_set[si];
        if (!s.wanted) continue;
        if (!BuildSetLocked(dev, (Set)si, clones[si], mb[si])) {
            s.failed = true;
            // Its clones stay listed until the next list change (released then); its entries are dropped now.
            DropSetLocked(s);
            Log("Clones: OFF for %s in this list (see the line above); %s renders at the game's size", kSetNames[si],
                kSetNames[si]);
        }
    }
    dev->Release();
    if (!g_quietBuild) LogListLocked();
    g_quietBuild = false;
    bool any = false;
    for (const SetState& s : g_set) any |= !s.entries.empty();
    g_phase = any ? Ready : Failed;
    for (int si = 0; si < kSets; ++si) {
        SetState& s = g_set[si];
        if (!s.wanted || s.failed) continue;
        StartProofLocked(s);
        size_t targets = 0;
        for (auto& [obj, rt] : g_rt) targets += rt.views[si] ? 1 : 0;
        Log("Clones: %s: %d clones in %u x %u (%.0f MB), %zu fields swapped per group (%zu D3D11 views, %zu render "
            "targets); %s",
            kSetNames[si], clones[si], s.w, s.h, mb[si], s.entries.size(), s.fwd.size(), targets,
            g_enabled ? "on from its next group" : "made, but off (setting or hotkey)");
    }
    return any;
}

// Outer R's copies asked for (WantRight): a slice of an array of four slices, else a texture like the shared one that
// starts with its contents. One of an array with fewer slices stays asked for.
void BuildRightsLocked(ID3D11DeviceContext* imm) {
    std::vector<ID3D11Resource*> later;
    ID3D11Device* dev = nullptr;
    imm->GetDevice(&dev);
    if (!dev) return;
    int made = 0, slices = 0, failed = 0;
    double mb = 0;
    for (ID3D11Resource* base : g_rightWant) {
        const auto owner = [&]() -> const Tex* {
            if (auto it = g_byRes.find(base); it != g_byRes.end()) return &g_tex[it->second];
            if (auto it = g_byClone.find(base); it != g_byClone.end()) return &g_tex[it->second];
            return nullptr;
        }();
        if (!owner || g_rights.count(base)) continue;
        D3D11_TEXTURE2D_DESC d = DescOfRes(base);
        RightRec rec;
        rec.w = owner->oslice && base == owner->res ? owner->osw : d.Width;
        rec.h = owner->oslice && base == owner->res ? owner->osh : d.Height;
        if (d.ArraySize == 4) {
            base->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&rec.tex);
            rec.slice = kRightSlice;
            ++slices;
        } else if (d.ArraySize != 1) {
            later.push_back(base);
            continue;
        } else {
            d.MiscFlags &= ~(UINT)(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                                   D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
            if (FAILED(dev->CreateTexture2D(&d, nullptr, &rec.tex))) rec.tex = nullptr;
            if (rec.tex) {
                t_internal = true;
                imm->CopyResource(rec.tex, base);
                t_internal = false;
                g_rightBase[rec.tex] = base;
                mb += Megabytes(d);
            }
        }
        if (!rec.tex) {
            ++failed;
            continue;
        }
        g_rights[base] = rec;
        ++made;
    }
    dev->Release();
    g_rightWant = std::move(later);
    if (made) MapsChanged();
    if ((made || failed) && g_rightLogs++ < kMaxResetLogs)
        Log("Clones: outer R's own copies: %d new (%d slices of arrays, %.0f MB)%s, %zu in all", made, slices, mb,
            failed ? ", some FAILED" : "", g_rights.size());
}

// Focus R's twins wanted since the last frame start: a texture like the focus clone, starting with its contents (what
// focus R saw in the shared clone), and a twin of each of focus's views of the clone.
void BuildTwinsLocked(ID3D11DeviceContext* imm) {
    g_twinPending = false;
    ID3D11Device* dev = nullptr;
    imm->GetDevice(&dev);
    if (!dev) return;
    int made = 0, views = 0, failed = 0;
    double mb = 0;
    for (auto& [obj, t] : g_tex)
        for (int k = 0; k < 2; ++k) {
            if (!t.twinWanted[k] || t.twin[k]) continue;
            t.twinWanted[k] = false;
            ID3D11Texture2D* c = t.clone[k ? FocusScene : Focus];
            if (!c) continue;
            D3D11_TEXTURE2D_DESC d = DescOf(c);
            // B20 K4: an identity clone is the engine's texture (its own flags).
            d.MiscFlags &= ~(UINT)(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                                   D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
            ID3D11Texture2D* tw = nullptr;
            // B12 step 5: the twin is the next slice (focus's own clone only).
            // B20 K5b with DLSS SR: so is a focus scene clone's twin (slice 2 of its array).
            const bool slice = (k == 0 && t.slice && (ID3D11Resource*)c == t.res) || (k == 1 && t.sslice);
            if (slice) {
                tw = c;
                tw->AddRef();
            } else if (FAILED(dev->CreateTexture2D(&d, nullptr, &tw)) || !tw) {
                ++failed;
                if (g_twinLogs < kMaxResetLogs) {
                    ++g_twinLogs;
                    Log("Clones: cannot create focus R's twin of the %s clone of %s (%u x %u fmt %d)",
                        kSetNames[k ? FocusScene : Focus], TexName(t), d.Width, d.Height, (int)d.Format);
                }
                continue;
            }
            t.twin[k] = tw;
            // Focus's views of the clone in either focus set (the swapped fields and the views made on the fly; a scene
            // set also holds views of focus's own clones of the textures it does not clone), each with its twin.
            std::vector<std::tuple<void*, void*, Set>> mine;
            for (Set s : {Focus, FocusScene})
                for (auto& [v, cv] : g_set[s].fwd) {
                    ID3D11Resource* r = ViewResource(cv);
                    if (!r) continue;
                    if (r == c) mine.emplace_back(v, cv, s);
                    r->Release();
                }
            bool ok = true;
            for (auto& [v, cv, s] : mine) ok = ok && TwinViewLocked(dev, v, cv, t, k, s);
            if (!ok) {  // a twin without all its views would let focus R write into focus L's clone: none
                for (auto& [v, cv, s] : mine) g_twin.erase(cv);
                g_grave.push_back(tw);
                t.twin[k] = nullptr;
                ++failed;
                continue;
            }
            if (!slice) {
                t_internal = true;
                imm->CopyResource(tw, c);
                t_internal = false;
                g_twin[c] = tw;
                MapsChanged();
                mb += Megabytes(d);
            }
            g_byClone[tw] = obj;
            views += (int)mine.size();
            ++made;
        }
    dev->Release();
    if (made && g_twinLogs < kMaxResetLogs) {
        ++g_twinLogs;
        size_t total = 0;
        double all = 0;
        for (auto& [obj, t] : g_tex)
            for (ID3D11Texture2D* tw : t.twin)
                if (tw) {
                    ++total;
                    all += CloneMb(t, tw);
                }
        Log("Clones: focus R's own clones: %d new twins (%.0f MB, %d views), %zu in all (%.0f MB)%s", made, mb, views,
            total, all, failed ? "; some FAILED (see above)" : "");
    }
}

// The D3D11 state bound now, with every view replaced by tr(view) (RTVs, DSV, SRVs of all stages, CS UAVs). Returns the
// bound target after it (the first RTV, else the DSV). none: tr replaces nothing.
template <class F>
void* TranslateWith(ID3D11DeviceContext* imm, bool none, F&& tr) {
    if (!imm) return nullptr;
    t_internal = true;
    bool any = false;
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    imm->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
    ID3D11RenderTargetView* nrtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    bool ch = false;
    void* bound = nullptr;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        nrtv[i] = (ID3D11RenderTargetView*)tr(rtv[i]);
        ch |= nrtv[i] != rtv[i];
        if (!bound) bound = nrtv[i];
    }
    ID3D11DepthStencilView* ndsv = (ID3D11DepthStencilView*)tr(dsv);
    ch |= ndsv != dsv;
    if (!bound) bound = ndsv;
    if (ch && !none) {
        imm->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nrtv, ndsv, 0,
                                                       D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
        any = true;
    }
    for (ID3D11RenderTargetView* v : rtv)
        if (v) v->Release();
    if (dsv) dsv->Release();
    if (none) {
        t_internal = false;
        return bound;
    }
    using GetFn = void (STDMETHODCALLTYPE ID3D11DeviceContext::*)(UINT, UINT, ID3D11ShaderResourceView**);
    using SetFn = void (STDMETHODCALLTYPE ID3D11DeviceContext::*)(UINT, UINT, ID3D11ShaderResourceView* const*);
    const struct {
        GetFn get;
        SetFn set;
    } stages[] = {
        {&ID3D11DeviceContext::VSGetShaderResources, &ID3D11DeviceContext::VSSetShaderResources},
        {&ID3D11DeviceContext::PSGetShaderResources, &ID3D11DeviceContext::PSSetShaderResources},
        {&ID3D11DeviceContext::GSGetShaderResources, &ID3D11DeviceContext::GSSetShaderResources},
        {&ID3D11DeviceContext::HSGetShaderResources, &ID3D11DeviceContext::HSSetShaderResources},
        {&ID3D11DeviceContext::DSGetShaderResources, &ID3D11DeviceContext::DSSetShaderResources},
        {&ID3D11DeviceContext::CSGetShaderResources, &ID3D11DeviceContext::CSSetShaderResources},
    };
    for (const auto& s : stages) {
        ID3D11ShaderResourceView* srv[kSrvSlots] = {};
        (imm->*s.get)(0, kSrvSlots, srv);
        ID3D11ShaderResourceView* nsrv[kSrvSlots];
        UINT lo = kSrvSlots, hi = 0;
        for (UINT i = 0; i < kSrvSlots; ++i) {
            nsrv[i] = (ID3D11ShaderResourceView*)tr(srv[i]);
            if (nsrv[i] != srv[i]) {
                lo = std::min(lo, i);
                hi = i + 1;
            }
        }
        if (lo < hi) {
            (imm->*s.set)(lo, hi - lo, nsrv + lo);
            any = true;
        }
        for (ID3D11ShaderResourceView* v : srv)
            if (v) v->Release();
    }
    ID3D11UnorderedAccessView* uav[kUavSlots] = {};
    imm->CSGetUnorderedAccessViews(0, kUavSlots, uav);
    ID3D11UnorderedAccessView* nuav[kUavSlots];
    ch = false;
    for (UINT i = 0; i < kUavSlots; ++i) {
        nuav[i] = (ID3D11UnorderedAccessView*)tr(uav[i]);
        ch |= nuav[i] != uav[i];
    }
    if (ch) {
        UINT keep[kUavSlots];
        for (UINT& k : keep) k = (UINT)-1;
        imm->CSSetUnorderedAccessViews(0, kUavSlots, nuav, keep);
        any = true;
    }
    for (ID3D11UnorderedAccessView* v : uav)
        if (v) v->Release();
    if (any) ++g_c.translated;
    t_internal = false;
    return bound;
}
// The bound views found in `map` replaced. `eye` 1: a translation to a focus clone view gives its twin when it has one.
void* TranslateLocked(ID3D11DeviceContext* imm, const std::unordered_map<void*, void*>& map, int eye = 0) {
    return TranslateWith(imm, map.empty(), [&](void* p) -> void* {
        if (!p) return p;
        auto it = map.find(p);
        return it == map.end() ? p : ForEye(it->second, eye);
    });
}

// ---------------------------------------------------------------- B17: two-slice arrays in place of engine textures

// A depth format the array gets a shader view bind for (mvr_pass reads both slices of the depth).
bool DepthTypeless(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_R24G8_TYPELESS || f == DXGI_FORMAT_R16_TYPELESS ||
           f == DXGI_FORMAT_R32G8X24_TYPELESS;
}

void PublishArraysLocked() {
    int n = 0;
    for (const ArrRec& a : g_arrs)
        if (n < kMaxArrays) {
            g_scratchList[n].store(a.scratch ? a.arr : nullptr, std::memory_order_relaxed);
            g_arrList[n++].store(a.arr, std::memory_order_relaxed);
        }
    for (int i = n; i < kMaxArrays; ++i) {
        g_arrList[i].store(nullptr, std::memory_order_relaxed);
        g_scratchList[i].store(nullptr, std::memory_order_relaxed);
    }
    g_arrOn.store(!g_arrs.empty(), std::memory_order_release);
    UpdateFastBit();
}

void WriteArrField(ArrRec& a, uint8_t* obj, void* addr, void* old, void* now, bool rt) {
    static_cast<IUnknown*>(now)->AddRef();  // the field's
    memcpy(addr, &now, 8);
    a.fields.push_back({obj, (uint8_t*)addr, old, now, rt});
}

// The engine's values back in the fields that still hold ours (rt: only the render target object's `only`, else all).
// raw: on a fault, without releasing anything.
void RestoreArrFields(ArrRec& a, uint8_t* only, bool raw) {
    for (size_t i = 0; i < a.fields.size();) {
        ArrField& f = a.fields[i];
        if (only && f.obj != only) {
            ++i;
            continue;
        }
        void* cur = nullptr;
        if (hooks::TryRead(f.addr, &cur, 8) && cur == f.now) {
            memcpy(f.addr, &f.old, 8);
            if (!raw) g_grave.push_back(static_cast<IUnknown*>(f.now));  // the field's reference
        }
        // A field the engine wrote itself keeps its value (and our reference, if it is still ours: never released).
        if (only) {
            a.fields.erase(a.fields.begin() + i);
            continue;
        }
        ++i;
    }
    if (!only) a.fields.clear();
}

// Record a's references to the grave and its translations dropped (its fields restored before).
void DropArrLocked(ArrRec& a) {
    for (void* k : a.keys) g_arrView.erase(k);
    g_arrRes.erase(a.old);
    ClearPlain();
    for (IUnknown* u : a.refs) g_grave.push_back(u);
    if (a.arr) g_grave.push_back(a.arr);
    if (a.old) g_grave.push_back(a.old);
    a = ArrRec{};
}

// All arrays out of the engine objects (the engine's textures and views back), released. The listed textures get
// their own D3D11 texture back.
void RestoreArraysLocked() {
    for (ArrRec& a : g_arrs) {
        RestoreArrFields(a, nullptr, false);
        if (auto it = g_tex.find(a.obj); it != g_tex.end() && it->second.res == a.arr) {
            g_byRes.erase(a.arr);
            it->second.res = a.old;
            g_byRes[a.old] = a.obj;
            MapsChanged();
        }
        DropArrLocked(a);
    }
    g_arrs.clear();
    g_arrView.clear();
    g_arrRes.clear();
    ClearPlain();
    g_arrWant.clear();
    PublishArraysLocked();
}

// A texture object (or a render target object) being destroyed: its fields get the engine's values back first.
void DestroyArraysOfLocked(uint8_t* obj, bool rt) {
    bool changed = false;
    for (size_t i = 0; i < g_arrs.size();) {
        ArrRec& a = g_arrs[i];
        if (rt) {
            RestoreArrFields(a, obj, false);
            ++i;
            continue;
        }
        if (a.obj != obj) {
            ++i;
            continue;
        }
        RestoreArrFields(a, nullptr, false);
        DropArrLocked(a);
        g_arrs.erase(g_arrs.begin() + i);
        changed = true;
    }
    if (changed) PublishArraysLocked();
}

// Frame start: an array whose texture field the engine replaced is dropped (its other fields stay as they are).
void CheckArraysLocked() {
    bool changed = false;
    for (size_t i = 0; i < g_arrs.size();) {
        ArrRec& a = g_arrs[i];
        void* cur = nullptr;
        if (hooks::TryRead(a.obj + kTexRes, &cur, 8) && cur == a.arr) {
            ++i;
            continue;
        }
        if (g_arrLogs < kMaxResetLogs) {
            ++g_arrLogs;
            Log("Clones: B17: the engine replaced the D3D11 texture of an object with a two-slice array (%p -> %p); "
                "that array is dropped",
                (void*)a.arr, cur);
        }
        // Fields that still hold ours keep them with the field's reference (never released: the engine may use them).
        a.fields.clear();
        if (auto it = g_tex.find(a.obj); it != g_tex.end() && it->second.res == a.arr) {
            g_byRes.erase(a.arr);
            it->second.res = (ID3D11Resource*)cur;
            if (cur) g_byRes[it->second.res] = a.obj;
            MapsChanged();
            g_dirty = true;  // the list is watched again
        }
        DropArrLocked(a);
        g_arrs.erase(g_arrs.begin() + i);
        changed = true;
    }
    if (changed) PublishArraysLocked();
}

// A view of a replaced texture on its array (made like v and noted in record a), or null.
void* ArrViewForLocked(ArrRec& a, void* v) {
    ID3D11Device* dev = nullptr;
    a.arr->GetDevice(&dev);
    if (!dev) return nullptr;
    int mip = -1;
    HRESULT hr = S_OK;
    IUnknown* nv = ViewLike(dev, v, a.arr, mip, &hr);
    dev->Release();
    if (!nv) {
        if (g_arrLogs < kMaxResetLogs) {
            ++g_arrLogs;
            Log("Clones: B17: cannot make view %p of the engine's texture on its two-slice array (0x%08lX)", v,
                (unsigned long)hr);
        }
        return nullptr;
    }
    static_cast<IUnknown*>(v)->AddRef();  // pinned: its address stays its own
    a.refs.push_back(static_cast<IUnknown*>(v));
    a.refs.push_back(nv);
    g_arrView[v] = nv;
    a.keys.push_back(v);
    MapsChanged();
    return nv;
}

void NoteArrFixLocked(const char* method, void* caller, bool lazy) {
    ++g_c.arrFix;
    if (lazy) ++g_c.arrLazy;
    if ((int)g_arrCallers.size() >= kMaxCallerLogs ||
        std::find(g_arrCallers.begin(), g_arrCallers.end(), caller) != g_arrCallers.end())
        return;
    g_arrCallers.push_back(caller);
    Log("Clones: B17: %s from %s reaches the engine's own %s of a texture replaced by a two-slice array; the array's "
        "used instead%s",
        method, Where(caller).c_str(), lazy ? "view (a view made on the array)" : "view or texture",
        (int)g_arrCallers.size() == kMaxCallerLogs ? " (further callers only counted)" : "");
}

// The view to use for v: the same view on the array when v belongs to a replaced texture, else v.
void* ArrViewLocked(void* v, const char* method, void* caller) {
    if (!v || g_arrs.empty()) return v;
    std::atomic<void*>& plain = g_arrPlain[((uintptr_t)v >> 4) & (kPlainCache - 1)];
    if (plain.load(std::memory_order_relaxed) == v) return v;
    if (auto it = g_arrView.find(v); it != g_arrView.end()) {
        NoteArrFixLocked(method, caller, false);
        return it->second;
    }
    ID3D11Resource* r = nullptr;
    static_cast<ID3D11View*>(v)->GetResource(&r);
    if (!r) return v;
    ArrRec* rec = nullptr;
    for (ArrRec& a : g_arrs)
        if (a.old == r) rec = &a;
    r->Release();
    if (!rec) {  // the arrays' own views land here too
        plain.store(v, std::memory_order_relaxed);
        return v;
    }
    void* nv = ArrViewForLocked(*rec, v);
    if (!nv) {
        plain.store(v, std::memory_order_relaxed);
        return v;
    }
    NoteArrFixLocked(method, caller, true);
    return nv;
}

ID3D11Resource* ArrResLocked(ID3D11Resource* r, const char* method, void* caller) {
    if (!r || g_arrs.empty()) return r;
    auto it = g_arrRes.find(r);
    if (it == g_arrRes.end()) return r;
    NoteArrFixLocked(method, caller, false);
    return it->second;
}

// Arrays asked for with more slices than they have (WantFourSlices): the engine's own texture back in its place with
// the array's slice 0 in it, so the build below makes the larger one. The clones are dropped before (they may be slices
// of the array). True: one was put back.
bool PutBackSmallArraysLocked(ID3D11DeviceContext* imm) {
    bool any = false;
    for (ArrWant& w : g_arrWant)
        for (size_t i = 0; i < g_arrs.size(); ++i) {
            ArrRec& a = g_arrs[i];
            if ((ID3D11Resource*)a.arr != w.res) continue;
            const UINT mips = DescOf(a.arr).MipLevels;
            t_internal = true;
            for (UINT m = 0; m < mips; ++m) imm->CopySubresourceRegion(a.old, m, 0, 0, 0, a.arr, m, nullptr);
            t_internal = false;
            RestoreArrFields(a, nullptr, false);
            w.res = a.old;
            w.outerSlice = w.outerSlice || a.outerSlice;
            if (auto it = g_tex.find(a.obj); it != g_tex.end() && it->second.res == a.arr) {
                g_byRes.erase(a.arr);
                it->second.res = a.old;
                g_byRes[a.old] = a.obj;
            }
            DropArrLocked(a);
            g_arrs.erase(g_arrs.begin() + i);
            any = true;
            break;
        }
    if (any) {
        MapsChanged();
        PublishArraysLocked();
    }
    return any;
}

// The arrays asked for since the last frame start, made and written into the engine objects. Returns the number made.
int BuildArraysLocked(ID3D11DeviceContext* imm) {
    std::vector<ArrWant> want;
    want.swap(g_arrWant);
    ID3D11Device* dev = nullptr;
    imm->GetDevice(&dev);
    if (!dev) return 0;
    int made = 0, failed = 0, views = 0, rtViews = 0;
    double mb = 0;
    for (const ArrWant& w : want) {
        ID3D11Resource* res = w.res;
        const UINT slices = w.slices;
        auto bt = g_byRes.find(res);
        if (bt == g_byRes.end() || g_arrRes.count(res) || (int)g_arrs.size() >= kMaxArrays) continue;
        uint8_t* obj = bt->second;
        Tex& t = g_tex[obj];
        void* cur = nullptr;
        if (!hooks::TryRead(obj + kTexRes, &cur, 8) || cur != res) continue;
        ID3D11Texture2D* t2 = nullptr;
        if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t2)) || !t2) continue;
        const D3D11_TEXTURE2D_DESC d = DescOf(t2);
        t2->Release();
        // B12: multisampled too (the forward pass's targets with MSAA; views of the engine's kind on an array of 2 see
        // slice 0, qvfr_mvr_test --views), then with one mip.
        if (d.ArraySize != 1 || (d.SampleDesc.Count != 1 && d.MipLevels != 1) || d.Usage != D3D11_USAGE_DEFAULT ||
            (d.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)) {
            if (g_arrLogs < kMaxResetLogs) {
                ++g_arrLogs;
                Log("Clones: B17: %s %u x %u fmt %d x%u arr %u gets no two-slice array (only single 2D textures)",
                    TexName(t), d.Width, d.Height, (int)d.Format, d.SampleDesc.Count, d.ArraySize);
            }
            continue;
        }
        D3D11_TEXTURE2D_DESC ad = d;
        // B12 step 5: three for the multisampled forward
        ad.ArraySize = slices >= 3 && d.MipLevels == 1 ? std::min(slices, 4u) : 2;
        ad.MiscFlags &= ~(UINT)(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                                D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
        if ((ad.BindFlags & D3D11_BIND_DEPTH_STENCIL) && DepthTypeless(ad.Format))
            ad.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        ArrRec a;
        a.obj = obj;
        a.outerSlice = w.outerSlice && ad.ArraySize >= 3;
        a.scratch = w.scratch;
        if (FAILED(dev->CreateTexture2D(&ad, nullptr, &a.arr)) || !a.arr) {
            ++failed;
            Log("Clones: B17: cannot create the %u-slice array of %s (%u x %u fmt %d)", ad.ArraySize, TexName(t),
                d.Width, d.Height, (int)d.Format);
            continue;
        }
        a.old = res;
        res->AddRef();
        a.mb = Megabytes(ad);
        // The engine's views of the texture: in the object's fields and in the render targets' view arrays.
        struct Plan {
            uint8_t* obj;
            void* addr;
            void* old;
            bool rt;
        };
        std::vector<Plan> plan;
        for (size_t off = kTexRes + 8; off + 8 <= kTexEnd; off += 8) {
            if (off == kTexSize) continue;
            void* v = nullptr;
            if (!hooks::TryRead(obj + off, &v, 8)) continue;
            ID3D11Resource* r = ViewResource(v);
            if (!r) continue;
            const bool mine = r == res;
            r->Release();
            if (mine) plan.push_back({obj, obj + off, v, false});
        }
        for (auto& [ro, rt] : g_rt)
            for (const RtArray& ra : kRtArrays) {
                uint16_t count = 0;
                void** arr = nullptr;
                if (!hooks::TryRead(ro + ra.countOff, &count, 2) || !hooks::TryRead(ro + ra.off, &arr, 8) || !arr)
                    continue;
                for (unsigned i = 0; i < std::min<unsigned>(count, kMaxRtViews); ++i) {
                    void* v = nullptr;
                    if (!hooks::TryRead(arr + i, &v, 8)) continue;
                    ID3D11Resource* r = ViewResource(v);
                    if (!r) continue;
                    const bool mine = r == res;
                    r->Release();
                    if (mine) plan.push_back({ro, arr + i, v, true});
                }
            }
        bool ok = true;
        std::vector<void*> now(plan.size());
        for (size_t i = 0; i < plan.size() && ok; ++i) {
            auto it = g_arrView.find(plan[i].old);
            now[i] = it != g_arrView.end() ? it->second : ArrViewForLocked(a, plan[i].old);
            ok = now[i] != nullptr;
        }
        if (!ok) {
            ++failed;
            RestoreArrFields(a, nullptr, false);
            DropArrLocked(a);
            continue;
        }
        // Slice 0 starts with the texture's contents (a pass may read last frame's). A single-sample array's other
        // slices (focus's slice clones) too: a new texture's memory may hold anything, NaN included, and a target that
        // is not cleared every frame would keep it.
        t_internal = true;
        const UINT filled = d.SampleDesc.Count == 1 ? ad.ArraySize : 1;
        for (UINT s = 0; s < filled; ++s)
            for (UINT m = 0; m < d.MipLevels; ++m)
                imm->CopySubresourceRegion(a.arr, D3D11CalcSubresource(m, s, d.MipLevels), 0, 0, 0, res, m, nullptr);
        t_internal = false;
        WriteArrField(a, obj, obj + kTexRes, res, a.arr, false);
        for (size_t i = 0; i < plan.size(); ++i) {
            WriteArrField(a, plan[i].obj, plan[i].addr, plan[i].old, now[i], plan[i].rt);
            ++(plan[i].rt ? rtViews : views);
        }
        g_byRes.erase(res);
        t.res = a.arr;  // t.desc stays the engine's (single): the clones stay single textures
        g_byRes[a.arr] = obj;
        g_arrRes[res] = a.arr;
        MapsChanged();
        ClearPlain();
        mb += a.mb;
        ++made;
        g_arrs.push_back(std::move(a));
    }
    dev->Release();
    PublishArraysLocked();
    if (made || failed) {
        double all = 0;
        for (const ArrRec& a : g_arrs) all += a.mb;
        g_arrMade += made;
        int three = 0, outer = 0;
        for (const ArrRec& a : g_arrs) {
            three += DescOf(a.arr).ArraySize >= 3;
            outer += a.outerSlice;
        }
        Log("Clones: B17: %d two-slice arrays in place of the engine's textures (%.0f MB; %d texture views, %d render "
            "target views replaced)%s; %zu in all (%.0f MB), %d of them with three slices (B12 step 5; %d with outer's "
            "clone as slice 0, B20 K5)",
            made, mb, views, rtViews, failed ? ", some FAILED (see above)" : "", g_arrs.size(), all, three, outer);
    }
    if (made) TranslateLocked(imm, g_arrView);
    return made;
}

// ---------------------------------------------------------------- engine device: render target size per context

// Every context whose size is a fraction of (fromW, fromH) gets the same fraction of (toW, toH) and its dirty flag.
// Raw (no lock, no logging): also used after a fault.
int MapDeviceSizes(uint32_t fromW, uint32_t fromH, uint32_t toW, uint32_t toH) {
    if (!g_dev) return 0;
    int n = 0;
    for (int k = 0; k < kDevContexts; ++k) {
        float* wh = (float*)(g_dev + g_devRtSize + k * g_devStride);
        float cur[2] = {}, to[2] = {};
        if (!hooks::TryRead(wh, cur, 8) || !MapSize(fromW, fromH, toW, toH, cur[0], cur[1], to[0], to[1])) continue;
        if (cur[0] == to[0] && cur[1] == to[1]) continue;
        wh[0] = to[0];
        wh[1] = to[1];
        g_dev[g_devDirty + k] = 1;
        ++n;
    }
    return n;
}

// The postprocess object's scene size, when it is (fromW, fromH), becomes (toW, toH). Raw, like MapDeviceSizes.
int MapPostSize(uint32_t fromW, uint32_t fromH, uint32_t toW, uint32_t toH) {
    uint8_t* post = nullptr;
    int32_t wh[2] = {};
    if (!g_dev || !hooks::TryRead(g_dev + g_devPost, &post, 8) || !post || !hooks::TryRead(post + kPostSize, wh, 8))
        return 0;
    if (wh[0] != (int32_t)fromW || wh[1] != (int32_t)fromH) return 0;
    wh[0] = (int32_t)toW;
    wh[1] = (int32_t)toH;
    memcpy(post + kPostSize, wh, 8);
    return 1;
}

// ---------------------------------------------------------------- viewports while clones are in

using RsVpFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
RsVpFn o_rsVp = nullptr;

void NoteCallerLocked(void* caller, const D3D11_VIEWPORT& v, const Target& t, bool fixed) {
    if ((int)g_callers.size() >= kMaxCallerLogs) return;
    if (std::find(g_callers.begin(), g_callers.end(), caller) != g_callers.end()) return;
    g_callers.push_back(caller);
    Log("Clones: viewport %.0f x %.0f at (%.0f, %.0f) for %s (clone %u x %u, original %u x %u) in a %s group, from %s; "
        "%s%s",
        v.Width, v.Height, v.TopLeftX, v.TopLeftY, t.name[0] ? t.name : "(no name)", t.cw, t.ch, t.ow, t.oh,
        kSetNames[g_cur], caller ? Where(caller).c_str() : "the state bound before the group",
        fixed ? "scaled to the clone" : "NOT scaled (clones_viewport_fix=0)",
        (int)g_callers.size() == kMaxCallerLogs ? " (further callers only counted)" : "");
}

// The viewports for the engine's request and the bound target: a viewport larger than the clone that fits in the
// original was computed for the original and is scaled to the clone. Set when it differs from what is set (always
// when `force`).
void ApplyViewportsLocked(void* caller, bool force) {
    if (!o_rsVp || !g_imm) return;
    D3D11_VIEWPORT eff[kMaxViewports];
    memcpy(eff, g_vpWant, sizeof(D3D11_VIEWPORT) * g_vpN);
    const SetState& s = g_set[g_cur];
    auto it = g_bound ? s.targets.find(g_bound) : s.targets.end();
    if (it != s.targets.end()) {
        const Target& t = it->second;
        const bool fix = Cfg().clonesViewportFix;
        for (UINT i = 0; i < g_vpN; ++i) {
            D3D11_VIEWPORT& v = eff[i];
            if (t.ltFull) {
                // The map's clone at the game's size: a viewport of the set's size (the engine's size for the view)
                // covers the whole clone.
                const auto seen = std::make_pair(v.Width, v.Height);
                if (g_ltVpSeen.size() < 8 && std::find(g_ltVpSeen.begin(), g_ltVpSeen.end(), seen) == g_ltVpSeen.end()) {
                    g_ltVpSeen.push_back(seen);
                    Log("Clones: viewport %.0f x %.0f at (%.0f, %.0f) on a game-size live track clone %u x %u in a %s "
                        "group, from %s",
                        v.Width, v.Height, v.TopLeftX, v.TopLeftY, t.cw, t.ch, kSetNames[g_cur],
                        caller ? Where(caller).c_str() : "the state bound before the group");
                }
                if (s.w && s.h && v.TopLeftX == 0 && v.TopLeftY == 0 && std::abs(v.Width - (float)s.w) < 0.5f &&
                    std::abs(v.Height - (float)s.h) < 0.5f && (s.w != t.cw || s.h != t.ch)) {
                    v.Width = (float)t.cw;
                    v.Height = (float)t.ch;
                    ++g_ltVpScaled;
                }
                continue;
            }
            if (v.Width <= t.cw + 0.5f && v.Height <= t.ch + 0.5f) continue;
            if (v.TopLeftX + v.Width > t.ow + 0.5f || v.TopLeftY + v.Height > t.oh + 0.5f) {
                ++g_c.vpOutside;
                if (g_outsideCallers.size() < 8 &&
                    std::find(g_outsideCallers.begin(), g_outsideCallers.end(), caller) == g_outsideCallers.end()) {
                    g_outsideCallers.push_back(caller);
                    Log("Clones: viewport %.0f x %.0f at (%.0f, %.0f) larger than the original of %s (clone %u x %u, "
                        "original %u x %u) in a %s group, from %s; left as it is",
                        v.Width, v.Height, v.TopLeftX, v.TopLeftY, t.name[0] ? t.name : "(no name)", t.cw, t.ch, t.ow,
                        t.oh, kSetNames[g_cur], caller ? Where(caller).c_str() : "the state bound before the group");
                }
                continue;
            }
            ++g_c.vpMismatch;
            NoteCallerLocked(caller, v, t, fix);
            if (!fix) continue;
            const float sx = (float)t.cw / t.ow, sy = (float)t.ch / t.oh;
            v.TopLeftX *= sx;
            v.Width *= sx;
            v.TopLeftY *= sy;
            v.Height *= sy;
            ++g_c.vpFixed;
        }
    }
    mvrpass::MapViewports(g_imm, g_vpN, eff, caller);  // B20 K2: outer's G-buffer pass in the corner layout
    if (!force && g_vpSetN == g_vpN && !memcmp(eff, g_vpSet, sizeof(D3D11_VIEWPORT) * g_vpN)) return;
    t_internal = true;
    o_rsVp(g_imm, g_vpN, eff);
    t_internal = false;
    memcpy(g_vpSet, eff, sizeof(D3D11_VIEWPORT) * g_vpN);
    g_vpSetN = g_vpN;
}

// Issue #10: a target bound while clones are in (only when the bound target changes) that is a listed texture neither
// kind wrote while learning: the learning missed it. It counts as written by the group's kind; the groups are watched
// again at the next frame start (RelearnLocked).
void NoteMissedLocked(void* bound, void* caller) {
    if (!bound || g_set[g_cur].targets.count(bound)) return;  // a view of a clone
    ID3D11Resource* r = nullptr;
    static_cast<ID3D11View*>(bound)->GetResource(&r);
    if (!r) return;
    auto it = g_byRes.find(r);
    r->Release();
    if (it == g_byRes.end()) return;
    Tex& t = g_tex[it->second];
    if (t.written[Outer] || t.written[Focus]) return;
    t.written[g_kind] = true;
    if (g_missed++ == 0)
        snprintf(g_missedWhat, sizeof(g_missedWhat), "%s %u x %u fmt %d in a %s group, from %s", TexName(t),
                 t.desc.Width, t.desc.Height, (int)t.desc.Format, kSetNames[g_cur], Where(caller).c_str());
}

void OnBindLocked(void* bound, void* caller) {
    if (!g_swapped || bound == g_bound) return;
    g_bound = bound;
    NoteMissedLocked(bound, caller);
    ApplyViewportsLocked(caller, false);
}

// ---------------------------------------------------------------- swap in and out

void RestoreLocked(ID3D11DeviceContext* imm) {
    SetLive(LiveOff);
    MsDimsUnbind();
    if (!g_swapped) return;
    if (g_right) TranslateLocked(imm, g_rightBack);  // the shared views first: only those are in the maps below
    g_swapped = false;
    g_vpActive = false;
    SetState& s = g_set[g_cur];
    int changed = 0;
    for (const Entry& e : s.entries) {
        uint64_t cur = 0;
        if (!ReadField(e, cur)) continue;
        if (cur == CloneValue(e, g_swapEye))
            WriteField(e, e.orig);
        else
            ++changed;
    }
    g_c.devSizes += MapDeviceSizes(s.w, s.h, g_gameW, g_gameH);
    g_c.postSizes += MapPostSize(s.w, s.h, g_gameW, g_gameH);
    TranslateLocked(imm, s.back);
    // The engine's last viewport request, as asked.
    if (imm && o_rsVp && g_vpN &&
        (g_vpSetN != g_vpN || memcmp(g_vpSet, g_vpWant, sizeof(D3D11_VIEWPORT) * g_vpN))) {
        t_internal = true;
        o_rsVp(imm, g_vpN, g_vpWant);
        t_internal = false;
    }
    g_bound = nullptr;
    if (changed) {
        // The engine replaced a field inside a group: its value stays, the list is watched again.
        ++g_c.changed;
        g_dirty = true;
        Log("Clones: %d fields changed by the engine during a %s group; list dropped", changed, kSetNames[g_cur]);
    }
}

bool PutBackRaw() {
    __try {
        g_vpActive = false;
        SetLive(LiveOff);
        if (g_swapped) {
            g_swapped = false;
            const SetState& s = g_set[g_cur];
            for (const Entry& e : s.entries) {
                uint64_t cur = 0;
                if (ReadField(e, cur) && cur == CloneValue(e, g_swapEye)) WriteField(e, e.orig);
            }
            MapDeviceSizes(s.w, s.h, g_gameW, g_gameH);
            MapPostSize(s.w, s.h, g_gameW, g_gameH);
        }
        // B17: the engine's own textures and views back (nothing released: a reference may still be in use).
        for (ArrRec& a : g_arrs) RestoreArrFields(a, nullptr, true);
        g_arrOn = false;
        for (auto& p : g_arrList) p.store(nullptr, std::memory_order_relaxed);
        UpdateFastBit();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Protect's handler runs after the unwinding (/EHa), so the lambda's lock is released; no Protect runs while this
// thread holds g_cm (our own D3D11 calls are not observed), so the lock below cannot be recursive.
void Fail(const char* where, unsigned long code) {
    std::lock_guard lock(g_cm);
    t_internal = false;
    if (g_failed) return;
    g_failed = true;
    g_phase = Failed;
    g_watch = false;
    SetLive(LiveOff);
    Log("ERROR: exception 0x%08lX in clones (%s); clones OFF for this session%s", code, where,
        PutBackRaw() ? "" : "; the originals could NOT be put back");
}

// ---------------------------------------------------------------- bind fix

bool Live(ID3D11DeviceContext* c) {
    return (g_live.load(std::memory_order_relaxed) != LiveOff || g_arrOn.load(std::memory_order_relaxed) ||
            g_right.load(std::memory_order_relaxed)) &&
           c == g_imm && !t_internal;
}

const Tex* TexOfResLocked(ID3D11Resource* r) {
    if (auto it = g_byRes.find(r); it != g_byRes.end()) return &g_tex[it->second];
    if (auto it = g_byClone.find(r); it != g_byClone.end()) return &g_tex[it->second];
    return nullptr;
}

const Tex* TexOfViewLocked(void* v) {
    ID3D11Resource* r = nullptr;
    static_cast<ID3D11View*>(v)->GetResource(&r);
    const Tex* t = r ? TexOfResLocked(r) : nullptr;
    if (r) r->Release();
    return t;
}

// Counts a translation and logs its caller once (up to 16). `t` null: found from `item` (a view or, with `res`, a
// resource) only for the log line.
void NoteFixLocked(bool toClone, const char* method, void* caller, void* item, bool res, bool lazy) {
    ++(toClone ? g_c.fixFwd : g_c.fixBack);
    if (lazy) ++g_c.lazy;
    if (toClone && g_set[g_cur].proofLeft > 0) ++g_set[g_cur].fixed;
    if ((int)g_fixCallers.size() >= kMaxCallerLogs) return;
    const std::pair<void*, bool> key{caller, toClone};
    if (std::find(g_fixCallers.begin(), g_fixCallers.end(), key) != g_fixCallers.end()) return;
    g_fixCallers.push_back(key);
    const Tex* t = res ? TexOfResLocked((ID3D11Resource*)item) : TexOfViewLocked(item);
    char what[96];
    if (t)
        snprintf(what, sizeof(what), "%s %u x %u fmt %d", TexName(*t), t->desc.Width, t->desc.Height,
                 (int)t->desc.Format);
    else
        snprintf(what, sizeof(what), "?");
    if (toClone)
        Log("Clones: bind fix: a %s group reaches the original %s through %s from %s, not through the swapped fields; "
            "its clone used instead%s%s",
            kSetNames[g_cur], what, method, Where(caller).c_str(), lazy ? " (a view made on the clone)" : "",
            (int)g_fixCallers.size() == kMaxCallerLogs ? " (further callers only counted)" : "");
    else
        Log("Clones: bind fix: %s %s group without clones reaches a clone of %s through %s from %s; the original "
            "used instead%s",
            KindOf(g_cur) == Outer ? "an" : "a", kSetNames[g_cur], what, method, Where(caller).c_str(),
            (int)g_fixCallers.size() == kMaxCallerLogs ? " (further callers only counted)" : "");
}

// LiveAfter: the view of outer's clone for a shader resource view of a texture only outer writes, else v.
void* AfterViewLocked(void* v) {
    const Tex* t = TexOfViewLocked(v);
    if (!t || !t->clone[Outer] || (ID3D11Resource*)t->clone[Outer] == t->res || t->written[Focus]) return v;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(static_cast<IUnknown*>(v)->QueryInterface(__uuidof(ID3D11ShaderResourceView), (void**)&srv))) return v;
    srv->Release();
    SetState& s = g_set[Outer];
    auto it = s.fwd.find(v);
    void* cv = it != s.fwd.end() ? it->second : nullptr;
    if (!cv) {
        if (g_lazyFailed.count(v)) return v;
        ID3D11Device* dev = nullptr;
        g_imm->GetDevice(&dev);
        cv = dev ? CloneViewLocked(s, dev, v, t->clone[Outer], *t) : nullptr;
        if (dev) dev->Release();
        if (!cv) g_lazyFailed.insert(v);
        static_cast<IUnknown*>(v)->AddRef();  // no other view gets its address while it is listed
        g_lazyRefs.push_back(static_cast<IUnknown*>(v));
        if (!cv) return v;
    }
    ++g_c.afterReads;
    if (!g_afterLogged) {
        g_afterLogged = true;
        const D3D11_TEXTURE2D_DESC d = DescOf(t->clone[Outer]);
        Log("Clones: outside the eye groups the game reads %s %u x %u fmt %d, which only outer writes (the desktop "
            "mirror); outer's clone %u x %u used instead",
            TexName(*t), t->desc.Width, t->desc.Height, (int)t->desc.Format, d.Width, d.Height);
    }
    return cv;
}

// The view to bind instead of v (v itself when nothing to translate).
bool IsArrayFast(ID3D11Resource* r);  // below (B17)
void* MapSharedViewLocked(void* v, const char* method, void* caller) {
    if (!v) return v;
    v = ArrViewLocked(v, method, caller);  // B17: a replaced texture's own view goes to its array first
    const int live = g_live.load(std::memory_order_relaxed);
    if (live == LiveBack) {
        for (const SetState& s : g_set)
            if (auto it = s.back.find(v); it != s.back.end()) {
                NoteFixLocked(false, method, caller, v, false, false);
                return it->second;
            }
        return v;
    }
    if (live == LiveAfter) return AfterViewLocked(v);
    if (live != LiveSwap) return v;
    // DLSS SR after the scene phase (the post set in): a view of a scene clone, held by a pass recorded while the scene
    // set was in, is the original's first, then goes on to the post set's clone below.
    if (g_post) {
        const SetState& sc = g_set[SceneOf(g_kind)];
        if (auto it = sc.back.find(v); it != sc.back.end()) v = it->second;
    }
    SetState& s = g_set[g_cur];
    const int eye = KindOf(g_cur) == Focus ? g_swapEye : 0;  // B20 K4: the focus scene set too
    // Focus R: a view of focus's shared clone (kept by a pointer) goes to its twin, and so does a translation.
    if (eye == 1)
        if (auto it = g_twin.find(v); it != g_twin.end()) {
            NoteFixLocked(true, method, caller, v, false, false);
            return it->second;
        }
    auto twinOf = [&](void* ov, void* cv) -> void* {
        if (eye != 1) return cv;
        if (void* tw = ForEye(cv, 1); tw != cv) return tw;
        ID3D11Resource* r = ViewResource(cv);
        if (!r) return cv;
        auto ct = g_byClone.find(r);
        r->Release();
        if (ct == g_byClone.end()) return cv;
        const Tex& tt = g_tex[ct->second];
        const int k = TwinSlotOf(tt, r);
        if (k < 0 || !tt.twin[k]) return cv;  // no twin: shared
        ID3D11Device* dev = nullptr;
        g_imm->GetDevice(&dev);
        void* tw = dev ? TwinViewLocked(dev, ov, cv, tt, k, g_cur) : nullptr;
        if (dev) dev->Release();
        return tw ? tw : cv;
    };
    if (auto it = s.fwd.find(v); it != s.fwd.end()) {
        NoteFixLocked(true, method, caller, v, false, false);
        return twinOf(v, it->second);
    }
    if (s.back.count(v) || g_lazyFailed.count(v)) return v;
    // A view the engine keeps outside the swapped fields: cloned on the fly when its texture has a clone.
    ID3D11Resource* r = nullptr;
    static_cast<ID3D11View*>(v)->GetResource(&r);
    if (!r) return v;
    auto bt = g_byRes.find(r);
    r->Release();
    if (bt == g_byRes.end()) return v;
    const Tex& t = g_tex[bt->second];
    ID3D11Texture2D* u = UseOf(t, g_cur);
    if (!u) return v;
    // B20 K5a (run 5 of 2026-11-16): outer's clone of this array is the array itself; a view of more than one of its
    // slices is the MVR pass's own (rebound after its passes): as it is. Its clone would be noted as a target of outer's
    // corner size, and the viewport fix would scale the pass's viewport back to outer's size. B20 K5b: the same for an
    // array whose outer clone is a texture of its own (the G-buffer's colors: the pass draws into the engine's array).
    if (KindOf(g_cur) == Outer && IsArrayFast(t.res) && SlicesOfView(v) > 1) return v;
    ID3D11Device* dev = nullptr;
    g_imm->GetDevice(&dev);
    void* cv = dev ? CloneViewLocked(s, dev, v, u, t) : nullptr;
    if (dev) dev->Release();
    if (!cv) {
        if (g_lazyFailed.insert(v).second) {  // referenced: no other view gets its address while it is listed
            static_cast<IUnknown*>(v)->AddRef();
            g_lazyRefs.push_back(static_cast<IUnknown*>(v));
        }
        return v;
    }
    static_cast<IUnknown*>(v)->AddRef();
    g_lazyRefs.push_back(static_cast<IUnknown*>(v));
    NoteFixLocked(true, method, caller, v, false, true);
    return twinOf(v, cv);
}

// While outer R's copies are in: the same view on outer R's copy of the view's texture (made at its first use), or v.
UINT FirstSliceOf(void* v);  // below
void* RightViewLocked(void* v) {
    if (!v || g_rightBack.count(v)) return v;
    if (auto it = g_rightFwd.find(v); it != g_rightFwd.end()) return it->second;
    ID3D11Resource* r = nullptr;
    static_cast<ID3D11View*>(v)->GetResource(&r);
    if (!r) return v;
    const auto it = g_rights.find(r);
    r->Release();
    if (it == g_rights.end()) return v;
    const RightRec& rec = it->second;
    // A view of other slices than the first is a pass's own (mvr_pass), not a view of outer.
    if (rec.slice && (FirstSliceOf(v) != 0 || SlicesOfView(v) > 1)) return v;
    ID3D11Device* dev = nullptr;
    g_imm->GetDevice(&dev);
    int mip = -1;
    HRESULT hr = S_OK;
    IUnknown* nv = dev ? ViewLike(dev, v, rec.tex, mip, &hr, rec.slice) : nullptr;
    if (dev) dev->Release();
    if (!nv) {
        if (g_rightLogs++ < kMaxResetLogs)
            Log("Clones: WARNING: no view like %p on outer R's copy (slice %u, 0x%08lX); outer L's is used", v, rec.slice, (unsigned long)hr);
        return v;
    }
    static_cast<IUnknown*>(v)->AddRef();  // its address stays its own
    g_rightRefs.push_back(static_cast<IUnknown*>(v));
    g_rightRefs.push_back(nv);
    g_rightFwd[v] = nv;
    g_rightBack[nv] = v;
    for (SetState& s : g_set)  // its size for the viewport check
        if (auto t = s.targets.find(v); t != s.targets.end()) {
            const Target tg = t->second;
            s.targets[nv] = tg;
        }
    MapsChanged();
    return nv;
}
void* MapViewLocked(void* v, const char* method, void* caller) {
    if (!g_right) return MapSharedViewLocked(v, method, caller);
    return g_rightBack.count(v) ? v : RightViewLocked(MapSharedViewLocked(v, method, caller));
}

ID3D11Resource* MapSharedResLocked(ID3D11Resource* r, const char* method, void* caller) {
    if (!r) return r;
    r = ArrResLocked(r, method, caller);  // B17
    const int live = g_live.load(std::memory_order_relaxed);
    if (live == LiveSwap) {
        if (g_post)  // DLSS SR: a scene clone is its original first (see MapViewLocked)
            if (auto it = g_byClone.find(r);
                it != g_byClone.end() && (ID3D11Resource*)g_tex[it->second].clone[SceneOf(g_kind)] == r)
                r = g_tex[it->second].res;
        const int eye = KindOf(g_cur) == Focus ? g_swapEye : 0;  // B20 K4: the focus scene set too
        if (eye == 1)  // focus R: focus's shared clone goes to its twin
            if (auto it = g_twin.find(r); it != g_twin.end()) {
                NoteFixLocked(true, method, caller, r, true, false);
                return (ID3D11Resource*)it->second;
            }
        auto it = g_byRes.find(r);
        if (it == g_byRes.end() || !UseOf(g_tex[it->second], g_cur)) return r;
        const Tex& t = g_tex[it->second];
        // B12 step 5: the array itself, so the call sees slice 0, not focus's. B20 K5: outer's slice 0 at the game's
        // size (not outer's), counted the same.
        if ((g_cur == Focus && t.slice) || (g_cur == Outer && t.oslice)) {
            ++g_sliceRes;
            if (g_sliceResCallers.size() < kMaxCallerLogs &&
                std::find(g_sliceResCallers.begin(), g_sliceResCallers.end(), caller) == g_sliceResCallers.end()) {
                g_sliceResCallers.push_back(caller);
                // B20 K5: D_Resolve sends a resolve to the group's slice and corner; B20 K5b: D_Copy and D_CopyRegion a
                // focus group's copy to its slice.
                const bool resolve = strcmp(method, "ResolveSubresource") == 0;
                const bool copy = strcmp(method, "CopyResource") == 0 || strcmp(method, "CopySubresourceRegion") == 0;
                if (g_cur == Outer)
                    Log("Clones: B20 K5 slices: an outer group's %s from %s takes %s, whose outer clone is slice 0 of "
                        "its array (%u x %u in the corner), as a resource (%s)",
                        method, Where(caller).c_str(), TexName(t), t.osw, t.osh,
                        resolve ? "resolved from slice 0 into the corner" : "the call sees the whole slice");
                else
                    Log("Clones: B12 slices: a focus group's %s from %s takes %s, whose focus clone is slice %d of its "
                        "array, as a resource (%s)",
                        method, Where(caller).c_str(), TexName(t), eye == 1 && t.twin[0] ? t.twinSlice : t.slice,
                        resolve ? "resolved from that slice"
                        : copy  ? "copied in that slice"
                                : "the call sees slice 0, not focus's");
            }
            return r;
        }
        NoteFixLocked(true, method, caller, r, true, false);
        return (ID3D11Resource*)ForEye(UseOf(t, g_cur), eye);
    }
    if (live == LiveBack) {
        auto it = g_byClone.find(r);
        if (it == g_byClone.end() || g_tex[it->second].res == r) return r;  // B12 step 5: a slice clone's array
        NoteFixLocked(false, method, caller, r, true, false);
        return g_tex[it->second].res;
    }
    return r;
}

ID3D11Resource* MapResLocked(ID3D11Resource* r, const char* method, void* caller) {
    if (g_right && r && g_rightBase.count(r)) return r;
    ID3D11Resource* const out = MapSharedResLocked(r, method, caller);
    if (!g_right) return out;
    const auto it = g_rights.find(out);
    return it == g_rights.end() ? out : (ID3D11Resource*)it->second.tex;  // a slice: the array itself (GroupSliceLocked)
}

// kMapViews: the state a view's mapping depends on besides the maps. LiveOff, LiveBack and LiveAfter map by the maps
// alone (the arrays, every set's views back, outer's clones); LiveSwap by the set in, the eye of the swap and the post
// phase.
uint32_t StateBit() {
    const int live = g_live.load(std::memory_order_relaxed);
    if (live == LiveAfter) return 1u << 26;
    if (g_right.load(std::memory_order_relaxed))  // outer groups only
        return live == LiveOff ? 1u << 20 : live == LiveBack ? 1u << 21 : 1u << (22 + ((int)g_cur & 2) + (g_post ? 1 : 0));
    if (live == LiveOff) return 1u;
    if (live == LiveBack) return 2u;
    return 4u << ((int)g_cur * 4 + (g_swapEye == 1 ? 2 : 0) + (g_post ? 1 : 0));
}

void UpdateFastBit() {
    if (g_watch.load(std::memory_order_relaxed)) {
        g_fastBit.store(kFastSlow, std::memory_order_relaxed);
        return;
    }
    if (g_live.load(std::memory_order_relaxed) == LiveOff && !g_arrOn.load(std::memory_order_relaxed) &&
        !g_right.load(std::memory_order_relaxed)) {
        g_fastBit.store(0, std::memory_order_relaxed);
        return;
    }
    if (g_mapMode.load(std::memory_order_relaxed) != kMapViews) {
        g_fastBit.store(kFastSlow, std::memory_order_relaxed);
        return;
    }
    g_fastBit.store(StateBit(), std::memory_order_relaxed);
}

__forceinline bool ViewSame(const void* v, uint32_t gen, uint32_t bit) {
    const ViewSet& s = ViewSetOf(v);
    for (size_t i = 0; i < kViewWays; ++i)
        if (s.v[i].load(std::memory_order_relaxed) == v) return s.gen[i] == gen && (s.mask[i] & bit);
    return false;
}

// v maps to itself in state `bit` while the maps are at generation gen.
void ViewNoteSame(void* v, uint32_t gen, uint32_t bit) {
    ViewSet& s = ViewSetOf(v);
    int slot = -1;
    for (int i = 0; i < (int)kViewWays; ++i)
        if (s.v[i].load(std::memory_order_relaxed) == v) slot = i;
    if (slot >= 0 && s.gen[slot] == gen) {
        s.mask[slot] |= bit;
        return;
    }
    if (slot < 0)
        for (int i = 0; i < (int)kViewWays; ++i)
            if (slot < 0 && (!s.v[i].load(std::memory_order_relaxed) || s.gen[i] != gen)) slot = i;
    if (slot < 0) slot = (int)(g_viewVictim++ & (kViewWays - 1));
    s.v[slot].store(nullptr, std::memory_order_relaxed);
    s.gen[slot] = gen;
    s.mask[slot] = bit;
    s.v[slot].store(v, std::memory_order_release);
}

// A view was made at v (device hooks, any thread): whatever was cached for a view there before is dropped.
void ViewMade(void* v) {
    if (!v) return;
    ViewSet& s = ViewSetOf(v);
    for (size_t i = 0; i < kViewWays; ++i) {
        void* want = v;
        s.v[i].compare_exchange_strong(want, nullptr, std::memory_order_relaxed);
    }
    void* want = v;
    g_arrPlain[((uintptr_t)v >> 4) & (kPlainCache - 1)].compare_exchange_strong(want, nullptr,
                                                                                 std::memory_order_relaxed);
    g_viewsMade.fetch_add(1, std::memory_order_relaxed);
}

// Slow path of MapViews (noinline so SEH Protect stays out of the cache-hit fast path).
template <class V>
__declspec(noinline) V* const* MapViewsLocked(V* const* views, UINT n, V** tmp, const char* method, void* caller,
                                              int mode, bool check) {
    bool changed = false;
    Protect(method, [&] {
        std::lock_guard lock(g_cm);
        if (g_live.load(std::memory_order_relaxed) == LiveOff && g_arrs.empty() && !g_right) return;
        // No change while the lock is held, but MapViewLocked may start a new generation: then no entry.
        const uint32_t gen = g_mapGen.load(std::memory_order_acquire);
        const uint32_t cgen = g_contentGen.load(std::memory_order_acquire);
        const uint32_t bit = StateBit();
        for (UINT i = 0; i < n; ++i) {
            tmp[i] = (V*)MapViewLocked(views[i], method, caller);
            changed |= tmp[i] != views[i];
            if (!views[i] || tmp[i] != views[i]) continue;
            if (mode == kMapGen && g_mapGen.load(std::memory_order_relaxed) == gen)
                g_same[SameSlot(views[i])] = {views[i], gen};
            else if (mode >= kMapViews && g_contentGen.load(std::memory_order_relaxed) == cgen)
                ViewNoteSame(views[i], cgen, bit);
        }
        if (!check) return;
        Bump(g_viewChecked);
        if (!changed) return;
        Bump(g_viewMismatch);
        if (g_mismatchLogs < kMaxCallerLogs) {
            ++g_mismatchLogs;
            UINT k = 0;
            while (k < n && tmp[k] == views[k]) ++k;
            Log("Clones: MAP CACHE MISMATCH: %s from %s: view %p maps to %p (live %d, set %s, eye %d, post %d), the "
                "view cache said itself%s",
                method, Where(caller).c_str(), (void*)views[k], (void*)tmp[k], g_live.load(), kSetNames[g_cur],
                g_swapEye, (int)g_post, g_mismatchLogs == kMaxCallerLogs ? " (further ones only counted)" : "");
        }
    });
    return changed ? tmp : views;
}

// The views to bind: `views` itself, or `tmp` (n entries) with translations.
template <class V>
V* const* MapViews(ID3D11DeviceContext* c, V* const* views, UINT n, V** tmp, const char* method, void* caller) {
    const uint32_t fb = g_fastBit.load(std::memory_order_relaxed);
    if (!fb || !views || !n || n > kMapMax) return views;
    if (fb != kFastSlow) {
        if (c != g_imm || t_internal) return views;
        hookprof::SubScope prof(hookprof::SCloneMap);
        const uint32_t gen = g_contentGen.load(std::memory_order_acquire);
        UINT i = 0;
        while (i < n && (!views[i] || ViewSame(views[i], gen, fb))) ++i;
        if (i == n) [[likely]] {
            Bump(g_viewHits);
            return views;
        }
        Bump(g_viewMiss);
        return MapViewsLocked(views, n, tmp, method, caller, kMapViews, false);
    }
    if (!Live(c)) return views;
    hookprof::SubScope prof(hookprof::SCloneMap);
    const bool watching = g_watch.load(std::memory_order_relaxed);  // learning and proof (Watching)
    const int mode = watching ? kMapLocked : g_mapMode.load(std::memory_order_relaxed);
    bool check = false;  // kMapCheck: a hit, mapped through the lock too
    if (mode >= kMapViews) {
        const uint32_t gen = g_contentGen.load(std::memory_order_acquire);
        const uint32_t bit = StateBit();
        UINT i = 0;
        while (i < n && (!views[i] || ViewSame(views[i], gen, bit))) ++i;
        if (i == n) {
            Bump(g_viewHits);
            if (mode != kMapCheck) return views;
            check = true;
        } else {
            Bump(g_viewMiss);
        }
    } else if (mode == kMapGen) {
        const uint32_t gen = g_mapGen.load(std::memory_order_acquire);
        UINT i = 0;
        for (; i < n; ++i) {
            const SameEntry& e = g_same[SameSlot(views[i])];
            if (views[i] && (e.v != views[i] || e.gen != gen)) break;
        }
        if (i == n) {
            g_sameHits.fetch_add(1, std::memory_order_relaxed);
            return views;
        }
        g_sameMiss.fetch_add(1, std::memory_order_relaxed);
    }
    return MapViewsLocked(views, n, tmp, method, caller, mode, check);
}

template <class V>
V* MapView(ID3D11DeviceContext* c, V* v, const char* method, void* caller) {
    V* tmp[1] = {};
    return *MapViews(c, &v, 1, tmp, method, caller);
}

ID3D11Resource* MapRes(ID3D11DeviceContext* c, ID3D11Resource* r, const char* method, void* caller) {
    if (!r || !Live(c)) return r;
    hookprof::SubScope prof(hookprof::SCloneMap);
    ID3D11Resource* out = r;
    Protect(method, [&] {
        std::lock_guard lock(g_cm);
        out = MapResLocked(r, method, caller);
    });
    return out;
}

// ---------------------------------------------------------------- observation (learning and proof groups)

void NoteLocked(ID3D11Resource* r, Use use, const char* method, void* caller) {
    if (!r) return;
    if (g_phase == Learning) {
        if (auto it = g_byRes.find(r); it != g_byRes.end()) {
            Tex& t = g_tex[it->second];
            (use == Write ? t.written : t.read)[g_kind] = true;
            if (use == Write && g_kind == Focus) {
                if (g_inLt)
                    t.ltW = true;
                else if (strncmp(method, "Clear", 5) != 0)
                    t.otherW = true;
            }
            if (use == Write && t.fr.d == 1) g_groupFull = true;  // issue #10: the group counts
            if (g_sr && g_post)
                t.post[g_kind] = true;
            else if (g_sr && use == Write)
                t.scene[g_kind] = true;
        } else if (use == Write && g_otherCount[g_kind] < kMaxOtherLogs && g_otherWritten.insert(r).second) {
            ++g_otherCount[g_kind];
            char line[280];
            ID3D11Texture2D* t = nullptr;
            if (SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) && t) {
                const D3D11_TEXTURE2D_DESC d = DescOf(t);
                t->Release();
                snprintf(line, sizeof(line), "  %p %u x %u fmt %d x%u (%s %s, from %s)%s", (void*)r, d.Width, d.Height,
                         (int)d.Format, d.SampleDesc.Count, kSetNames[g_cur], method, Where(caller).c_str(),
                         FractionOf(d.Width, d.Height).d ? "  GAME SIZE (fraction), not from the engine factory" : "");
            } else {
                snprintf(line, sizeof(line), "  %p not a 2D texture (%s %s, from %s)", (void*)r, kSetNames[g_cur],
                         method, Where(caller).c_str());
            }
            g_otherLines.push_back(line);
        }
        return;
    }
    SetState& s = g_set[g_cur];
    // B20 K4: an identity focus clone is the original itself: a clone use in a focus group only. B20 K5: so is outer's
    // slice clone (the array) in an outer group.
    if (auto bc = g_byClone.find(r);
        bc != g_byClone.end() && (g_tex[bc->second].res != r || KindOf(g_cur) == Focus ||
                                  (KindOf(g_cur) == Outer && g_tex[bc->second].oslice))) {
        ++s.cloneUses;
        return;
    }
    auto it = g_byRes.find(r);
    if (it == g_byRes.end() || !UseOf(g_tex[it->second], g_cur)) return;
    ++(use == Write ? s.leakWrites : s.leakReads);
    if (s.proofGroup < kProofDetail) ++s.detail[s.proofGroup];
    if (s.leakLogs < kMaxLeakLogs) {
        ++s.leakLogs;
        Log("Clones: LEAK: %s group %d of the proof (frame %llu) %s the original %s through %s from %s%s",
            kSetNames[g_cur], s.proofGroup + 1, (unsigned long long)g_frame, use == Write ? "writes" : "reads",
            TexName(g_tex[it->second]), method, Where(caller).c_str(),
            s.leakLogs == kMaxLeakLogs ? " (further leaks only counted)" : "");
    }
}

bool Watching() { return g_watch.load(std::memory_order_relaxed); }

template <class V>
void ObserveViews(ID3D11DeviceContext* c, Use use, const char* method, V* const* views, UINT n, void* caller) {
    if (t_internal || c != g_imm || !views) return;
    Protect(method, [&] {
        std::lock_guard lock(g_cm);
        if (!g_inGroup) return;
        for (UINT i = 0; i < n && i < 128; ++i) {
            if (!views[i]) continue;
            ID3D11Resource* r = nullptr;
            views[i]->GetResource(&r);
            // B20 K5b (run 1 of 2026-11-16: LEAKs in the proof after the arrays): a view of more than one slice of an
            // array of ours in an outer group is the MVR pass's own (the G-buffer's colors draw into the engine's array):
            // a clone use. The engine's views of it see one slice.
            if (r && KindOf(g_cur) == Outer && IsArrayFast(r) && SlicesOfView(views[i]) > 1)
                ++g_set[g_cur].cloneUses;
            else
                NoteLocked(r, use, method, caller);
            if (r) r->Release();
        }
    });
}

void ObserveRes(ID3D11DeviceContext* c, Use use, const char* method, ID3D11Resource* r, void* caller) {
    if (t_internal || c != g_imm || !r) return;
    Protect(method, [&] {
        std::lock_guard lock(g_cm);
        if (g_inGroup) NoteLocked(r, use, method, caller);
    });
}

// A target bind while clones are in: the bound target for the viewport check.
void TrackBind(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
               void* caller) {
    if (!g_vpActive.load(std::memory_order_relaxed) || t_internal || c != g_imm) return;
    void* bound = nullptr;
    for (UINT i = 0; rtv && i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && !bound; ++i) bound = rtv[i];
    if (!bound) bound = dsv;
    Protect("bind", [&] {
        std::lock_guard lock(g_cm);
        OnBindLocked(bound, caller);
    });
}

// The size of a render target or depth view at its mip, and what its texture is to the clones.
bool TargetSize(void* v, uint32_t& w, uint32_t& h, char* what, size_t n) {
    ID3D11Resource* r = nullptr;
    static_cast<ID3D11View*>(v)->GetResource(&r);
    if (!r) return false;
    ID3D11Texture2D* t = nullptr;
    bool ok = SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) && t;
    if (ok) {
        const D3D11_TEXTURE2D_DESC d = DescOf(t);
        t->Release();
        UINT mip = 0;
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11DepthStencilView* dsv = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(v)->QueryInterface(__uuidof(ID3D11RenderTargetView), (void**)&rtv)) && rtv) {
            D3D11_RENDER_TARGET_VIEW_DESC vd{};
            rtv->GetDesc(&vd);
            rtv->Release();
            mip = vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? vd.Texture2D.MipSlice
                  : vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? vd.Texture2DArray.MipSlice : 0;
        } else if (SUCCEEDED(static_cast<IUnknown*>(v)->QueryInterface(__uuidof(ID3D11DepthStencilView), (void**)&dsv)) &&
                   dsv) {
            D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
            dsv->GetDesc(&vd);
            dsv->Release();
            mip = vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D ? vd.Texture2D.MipSlice
                  : vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY ? vd.Texture2DArray.MipSlice : 0;
        }
        w = MipSize(d.Width, mip);
        h = MipSize(d.Height, mip);
        const char* role = "unlisted";
        const Tex* x = nullptr;
        if (auto it = g_byClone.find(r); it != g_byClone.end()) {
            role = "clone of";
            x = &g_tex[it->second];
        } else if (auto it2 = g_byRes.find(r); it2 != g_byRes.end()) {
            x = &g_tex[it2->second];
            role = x->clone[g_cur] ? "ORIGINAL of cloned" : "shared";
        }
        snprintf(what, n, "%u x %u fmt %d x%u %s%s%s", w, h, (int)d.Format, d.SampleDesc.Count, role, x ? " " : "",
                 x ? TexName(*x) : "");
    }
    r->Release();
    return ok;
}

// In proof groups: render targets and depth bound together must have one size; a mix of clone and original sizes is
// refused by D3D11 (nothing is drawn). Counted, the first callers logged with every bound target.
void CheckTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
                  const char* method, void* caller) {
    if (t_internal || c != g_imm) return;
    Protect(method, [&] {
        std::lock_guard lock(g_cm);
        if (!g_swapped) return;
        uint32_t w0 = 0, h0 = 0;
        bool first = true, mismatch = false;
        char desc[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT + 1][160] = {};
        UINT nd = 0;
        auto add = [&](void* v, const char* slot) {
            uint32_t w = 0, h = 0;
            char what[128];
            if (!v || !TargetSize(v, w, h, what, sizeof(what))) return;
            snprintf(desc[nd++], sizeof(desc[0]), "%s %s", slot, what);
            if (first) {
                w0 = w;
                h0 = h;
                first = false;
            } else if (w != w0 || h != h0) {
                mismatch = true;
            }
        };
        static const char* const slots[] = {"RTV0", "RTV1", "RTV2", "RTV3", "RTV4", "RTV5", "RTV6", "RTV7"};
        for (UINT i = 0; rtv && i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) add(rtv[i], slots[i]);
        add(dsv, "DSV");
        if (!mismatch) return;
        ++g_c.sizeMismatch;
        if (g_mismatchCallers.size() >= kMaxCallerLogs ||
            std::find(g_mismatchCallers.begin(), g_mismatchCallers.end(), caller) != g_mismatchCallers.end())
            return;
        g_mismatchCallers.push_back(caller);
        std::string line;
        for (UINT i = 0; i < nd; ++i) line += std::string(i ? "; " : "") + desc[i];
        Log("Clones: SIZE MISMATCH: a %s group binds targets of different sizes through %s from %s: %s", kSetNames[g_cur],
            method, Where(caller).c_str(), line.c_str());
    });
}

// ---------------------------------------------------------------- D3D11 detours

using SetSrvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
SetSrvFn o_psSrv = nullptr, o_vsSrv = nullptr, o_csSrv = nullptr, o_gsSrv = nullptr;
using OmUavFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                         ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*,
                                         const UINT*);
OmUavFn o_omUav = nullptr;
using CsUavFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
CsUavFn o_csUav = nullptr;
using CopyRegionFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT,
                                              ID3D11Resource*, UINT, const D3D11_BOX*);
CopyRegionFn o_copyRegion = nullptr;
using CopyFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
CopyFn o_copy = nullptr;
using ResolveFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT,
                                           DXGI_FORMAT);
ResolveFn o_resolve = nullptr;
using ClearRtvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
ClearRtvFn o_clearRtv = nullptr;
using ClearDsvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
ClearDsvFn o_clearDsv = nullptr;
using ClearUavUFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11UnorderedAccessView*, const UINT[4]);
ClearUavUFn o_clearUavU = nullptr;
using ClearUavFFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11UnorderedAccessView*, const FLOAT[4]);
ClearUavFFn o_clearUavF = nullptr;
using MipsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11ShaderResourceView*);
MipsFn o_mips = nullptr;

__forceinline void TrackPsSrv(UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    const uint32_t epoch = g_psEpoch;
    if (n == 1) {
        if (s < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) g_psSlot[s] = {v ? v[0] : nullptr, epoch};
        return;
    }
    if (s >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) return;
    const UINT end = std::min(n, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - s);
    if (v) {
        for (UINT i = 0; i < end; ++i) g_psSlot[s + i] = {v[i], epoch};
    } else {
        for (UINT i = 0; i < end; ++i) g_psSlot[s + i] = {nullptr, epoch};
    }
}

__declspec(noinline) void SetSrvSlow(SetSrvFn orig, const char* m, ID3D11DeviceContext* c, UINT s, UINT n,
                                     ID3D11ShaderResourceView* const* v, void* caller, bool track, bool missCounted) {
    ID3D11ShaderResourceView* tmp[kMapMax];
    v = missCounted ? MapViewsLocked(v, n, tmp, m, caller, kMapViews, false) : MapViews(c, v, n, tmp, m, caller);
    if (track) TrackPsSrv(s, n, v);
    if (Watching()) ObserveViews(c, Read, m, v, n, caller);
    hookprof::Orig o;
    orig(c, s, n, v);
}

// Each detour first translates (bind fix), then observes what is really bound (learning and proof).
__forceinline void SetSrv(SetSrvFn orig, const char* m, ID3D11DeviceContext* c, UINT s, UINT n,
                          ID3D11ShaderResourceView* const* v, void* caller, hookprof::Kind kind, bool track = false) {
    hookprof::Scope prof(kind);
    const uint32_t fb = g_fastBit.load(std::memory_order_relaxed);
    if (fb == kFastSlow || hookprof::On()) [[unlikely]] {
        SetSrvSlow(orig, m, c, s, n, v, caller, track, false);
        return;
    }
    if (fb && v && n && n <= kMapMax && c == g_imm && !t_internal) {
        const uint32_t gen = g_contentGen.load(std::memory_order_acquire);
        UINT i = 0;
        while (i < n && (!v[i] || ViewSame(v[i], gen, fb))) ++i;
        if (i == n) [[likely]] {
            Bump(g_viewHits);
        } else {
            Bump(g_viewMiss);
            SetSrvSlow(orig, m, c, s, n, v, caller, track, true);
            return;
        }
    }
    if (track) TrackPsSrv(s, n, v);
    orig(c, s, n, v);
}
void STDMETHODCALLTYPE D_PSSetSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    const bool imm = c == g_imm;
    if (s + n > kPsWatchSlot && imm) Bump32(g_psHighGen);
    SetSrv(o_psSrv, "PSSetShaderResources", c, s, n, v, _ReturnAddress(), hookprof::KPsSrv, imm);
}
void STDMETHODCALLTYPE D_VSSetSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    SetSrv(o_vsSrv, "VSSetShaderResources", c, s, n, v, _ReturnAddress(), hookprof::KOtherSrv);
}
void STDMETHODCALLTYPE D_CSSetSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    SetSrv(o_csSrv, "CSSetShaderResources", c, s, n, v, _ReturnAddress(), hookprof::KOtherSrv);
}
void STDMETHODCALLTYPE D_GSSetSrv(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    SetSrv(o_gsSrv, "GSSetShaderResources", c, s, n, v, _ReturnAddress(), hookprof::KOtherSrv);
}
void STDMETHODCALLTYPE D_OMSetRtUav(ID3D11DeviceContext* c, UINT nr, ID3D11RenderTargetView* const* rtv,
                                    ID3D11DepthStencilView* dsv, UINT us, UINT nu, ID3D11UnorderedAccessView* const* uav,
                                    const UINT* counts) {
    hookprof::Scope prof(hookprof::KTargets);
    void* caller = _ReturnAddress();
    const bool targets = nr != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL;
    const char* m = "OMSetRenderTargetsAndUnorderedAccessViews";
    ID3D11RenderTargetView* trtv[kMapMax];
    ID3D11UnorderedAccessView* tuav[kMapMax];
    if (targets) {
        rtv = MapViews(c, rtv, nr, trtv, m, caller);
        dsv = MapView(c, dsv, m, caller);
    }
    if (nu != D3D11_KEEP_UNORDERED_ACCESS_VIEWS) uav = MapViews(c, uav, nu, tuav, m, caller);
    // MVR gate B7: its copies during the test run.
    ID3D11RenderTargetView* mrtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ID3D11DepthStencilView* mdsv = nullptr;
    if (targets && nr <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && mvrpass::MapTargets(c, nr, rtv, dsv, mrtv, &mdsv)) {
        rtv = mrtv;
        dsv = mdsv;
    }
    if (Watching()) {
        if (targets) {
            ObserveViews(c, Write, m, rtv, nr, caller);
            ObserveViews(c, Write, m, &dsv, 1, caller);
        }
        if (nu != D3D11_KEEP_UNORDERED_ACCESS_VIEWS) ObserveViews(c, Write, m, uav, nu, caller);
    }
    {
        hookprof::Orig o;
        o_omUav(c, nr, rtv, dsv, us, nu, uav, counts);
    }
    if (targets) {
        TrackBind(c, nr, rtv, dsv, caller);
        if (Watching()) CheckTargets(c, nr, rtv, dsv, m, caller);
    }
}
void STDMETHODCALLTYPE D_CSSetUav(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11UnorderedAccessView* const* uav,
                                  const UINT* counts) {
    hookprof::Scope prof(hookprof::KCsUav);
    void* caller = _ReturnAddress();
    ID3D11UnorderedAccessView* tmp[kMapMax];
    uav = MapViews(c, uav, n, tmp, "CSSetUnorderedAccessViews", caller);
    if (Watching()) ObserveViews(c, Write, "CSSetUnorderedAccessViews", uav, n, caller);
    hookprof::Orig o;
    o_csUav(c, s, n, uav, counts);
}
// Device: every view made drops what the view cache held for its address (a released view's address reused).
using CreateSrvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*,
                                                ID3D11ShaderResourceView**);
using CreateUavFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*,
                                                ID3D11UnorderedAccessView**);
using CreateRtvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*,
                                                ID3D11RenderTargetView**);
using CreateDsvFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*,
                                                ID3D11DepthStencilView**);
using CreateSrv1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device3*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC1*,
                                                 ID3D11ShaderResourceView1**);
using CreateUav1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device3*, ID3D11Resource*,
                                                 const D3D11_UNORDERED_ACCESS_VIEW_DESC1*, ID3D11UnorderedAccessView1**);
using CreateRtv1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device3*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC1*,
                                                 ID3D11RenderTargetView1**);
CreateSrvFn o_createSrv = nullptr;
CreateUavFn o_createUav = nullptr;
CreateRtvFn o_createRtv = nullptr;
CreateDsvFn o_createDsv = nullptr;
CreateSrv1Fn o_createSrv1 = nullptr;
CreateUav1Fn o_createUav1 = nullptr;
CreateRtv1Fn o_createRtv1 = nullptr;
template <class T>
HRESULT Made(HRESULT hr, T** out) {
    if (SUCCEEDED(hr) && out && *out) ViewMade(*out);
    return hr;
}
HRESULT STDMETHODCALLTYPE D_CreateSrv(ID3D11Device* d, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc,
                                      ID3D11ShaderResourceView** out) {
    return Made(o_createSrv(d, r, desc, out), out);
}
HRESULT STDMETHODCALLTYPE D_CreateUav(ID3D11Device* d, ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc,
                                      ID3D11UnorderedAccessView** out) {
    return Made(o_createUav(d, r, desc, out), out);
}
HRESULT STDMETHODCALLTYPE D_CreateRtv(ID3D11Device* d, ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* desc,
                                      ID3D11RenderTargetView** out) {
    return Made(o_createRtv(d, r, desc, out), out);
}
HRESULT STDMETHODCALLTYPE D_CreateDsv(ID3D11Device* d, ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc,
                                      ID3D11DepthStencilView** out) {
    return Made(o_createDsv(d, r, desc, out), out);
}
HRESULT STDMETHODCALLTYPE D_CreateSrv1(ID3D11Device3* d, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc,
                                       ID3D11ShaderResourceView1** out) {
    return Made(o_createSrv1(d, r, desc, out), out);
}
HRESULT STDMETHODCALLTYPE D_CreateUav1(ID3D11Device3* d, ID3D11Resource* r,
                                       const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc, ID3D11UnorderedAccessView1** out) {
    return Made(o_createUav1(d, r, desc, out), out);
}
HRESULT STDMETHODCALLTYPE D_CreateRtv1(ID3D11Device3* d, ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC1* desc,
                                       ID3D11RenderTargetView1** out) {
    return Made(o_createRtv1(d, r, desc, out), out);
}

void GroupSlices(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src, UINT& dsl, UINT& ssl);  // below
UINT MipsOf(ID3D11Resource* r) {
    ID3D11Texture2D* t = nullptr;
    if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) || !t) return 0;
    const UINT m = DescOf(t).MipLevels;
    t->Release();
    return m;
}
void STDMETHODCALLTYPE D_CopyRegion(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, UINT x, UINT y, UINT z,
                                    ID3D11Resource* src, UINT ss, const D3D11_BOX* box) {
    hookprof::Scope prof(hookprof::KCopy);
    void* caller = _ReturnAddress();
    dst = MapRes(c, dst, "CopySubresourceRegion", caller);
    src = MapRes(c, src, "CopySubresourceRegion", caller);
    if (Watching()) {
        ObserveRes(c, Write, "CopySubresourceRegion", dst, caller);
        ObserveRes(c, Read, "CopySubresourceRegion", src, caller);
    }
    // B20 K5b: a focus group's slice clone: the game's subresource (of its single texture) in the group's slice.
    UINT dsl = 0, ssl = 0;
    GroupSlices(c, dst, src, dsl, ssl);
    if (dsl)
        if (const UINT m = MipsOf(dst)) ds = D3D11CalcSubresource(ds % m, dsl, m);
    if (ssl)
        if (const UINT m = MipsOf(src)) ss = D3D11CalcSubresource(ss % m, ssl, m);
    mvrpass::NoteCopy(c, dst, ds);
    hookprof::Orig o;
    o_copyRegion(c, dst, ds, x, y, z, src, ss, box);
}
bool IsArrayFast(ID3D11Resource* r) {
    for (const auto& p : g_arrList)
        if (p.load(std::memory_order_relaxed) == r) return true;
    return false;
}
// B20 K5b with DLSS SR: a focus scene clone that is a three-slice array; or either kind of slice array.
bool IsSceneArrayFast(ID3D11Resource* r) {
    if (!g_sceneArrOn.load(std::memory_order_relaxed)) return false;
    for (const auto& p : g_sceneArrList)
        if (p.load(std::memory_order_relaxed) == r) return true;
    return false;
}
bool SliceArrayFast(ID3D11Resource* r) { return IsArrayFast(r) || IsSceneArrayFast(r); }
bool AnySliceArrays() {
    return g_arrOn.load(std::memory_order_acquire) || g_sceneArrOn.load(std::memory_order_acquire);
}

// B17: CopyResource with a two-slice array on either side copies slice 0's subresources (a single texture and an array
// cannot be copied as a whole; two arrays need only slice 0). B20 K5b: the slices `dsl` and `ssl` instead (a focus
// group's slice clone, GroupSlices). False: not such a copy.
bool CopySlice0(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src, UINT dsl, UINT ssl, void* caller) {
    if (!AnySliceArrays() || !dst || !src || !o_copyRegion || (!SliceArrayFast(dst) && !SliceArrayFast(src)))
        return false;
    ID3D11Texture2D *d2 = nullptr, *s2 = nullptr;
    dst->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&d2);
    src->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&s2);
    bool ok = d2 && s2;
    if (ok) {
        const D3D11_TEXTURE2D_DESC dd = DescOf(d2), sd = DescOf(s2);
        ok = dd.Width == sd.Width && dd.Height == sd.Height && dd.MipLevels == sd.MipLevels && dd.ArraySize <= 4 &&
             sd.ArraySize <= 4 && dd.SampleDesc.Count == sd.SampleDesc.Count &&
             dd.SampleDesc.Quality == sd.SampleDesc.Quality;  // B12: multisampled as a whole subresource
        // Only one slice is copied: a copy that wants the whole array (a module's own) reads slices nothing wrote.
        static std::atomic<bool> logged{false};
        if (ok && dd.ArraySize > 1 && !SliceArrayFast(dst) && !logged.exchange(true, std::memory_order_relaxed))
            Log("Clones: WARNING: CopyResource of %ux%u x%u (format %d) into an array of %u slices copies slice %u into slice %u alone "
                "(from %s); logged once",
                sd.Width, sd.Height, sd.ArraySize, (int)sd.Format, dd.ArraySize, ssl < sd.ArraySize ? ssl : 0,
                dsl < dd.ArraySize ? dsl : 0, Where(caller).c_str());
        for (UINT m = 0; ok && m < dd.MipLevels; ++m) {
            hookprof::Orig o;  // the copy the game asked for
            o_copyRegion(c, dst, D3D11CalcSubresource(m, dsl < dd.ArraySize ? dsl : 0, dd.MipLevels), 0, 0, 0, src,
                         D3D11CalcSubresource(m, ssl < sd.ArraySize ? ssl : 0, sd.MipLevels), nullptr);
        }
    }
    if (d2) d2->Release();
    if (s2) s2->Release();
    if (ok) g_arrCopies.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

// B20 K5b: in a focus group whose clone of an array is one of its slices (focus L's slice 1, focus R's twin slice 2;
// the G-buffer's colors without DLSS SR), the engine's copy of that texture goes to the slice (the call alone would see
// slice 0, outer's scratch). 0: slice 0 (not such a texture, or outside the groups).
// The texture whose clone in the set in now is `r` itself and one of the slice arrays: the engine's array (B12 step 5,
// B20 K5), or (B20 K5b with DLSS SR) a focus scene clone of ours that is one. u: that clone. Null: neither.
const Tex* SliceTexLocked(ID3D11Resource* r, ID3D11Texture2D*& u) {
    u = nullptr;
    if (auto it = g_byRes.find(r); it != g_byRes.end()) {
        const Tex& t = g_tex[it->second];
        u = UseOf(t, g_cur);
        return (ID3D11Resource*)u == r ? &t : nullptr;
    }
    if (auto it = g_byClone.find(r); it != g_byClone.end()) {
        const Tex& t = g_tex[it->second];
        u = UseOf(t, g_cur);
        return g_cur == FocusScene && t.sslice && (ID3D11Resource*)u == r ? &t : nullptr;
    }
    return nullptr;
}
// The swap in place is focus R's with a twin of clone u (its twin slot's).
bool TwinNowLocked(const Tex& t, ID3D11Texture2D* u) {
    const int k = TwinSlotOf(t, u);
    return g_swapEye == 1 && k >= 0 && t.twin[k];
}
UINT GroupSliceLocked(ID3D11Resource* r) {
    if (g_right && r)
        if (auto it = g_rights.find(r); it != g_rights.end() && it->second.slice) return it->second.slice;
    if (!r || g_live.load(std::memory_order_relaxed) != LiveSwap || !g_swapped) return 0;
    ID3D11Texture2D* u = nullptr;
    const Tex* t = SliceTexLocked(r, u);
    return t ? SliceOfLocked(*t, g_cur, u, TwinNowLocked(*t, u)) : 0;
}
void GroupSlices(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src, UINT& dsl, UINT& ssl) {
    dsl = ssl = 0;
    if (t_internal || c != g_imm || !AnySliceArrays() ||
        !((dst && SliceArrayFast(dst)) || (src && SliceArrayFast(src))))
        return;
    Protect("Copy (slice)", [&] {
        std::lock_guard lock(g_cm);
        dsl = GroupSliceLocked(dst);
        ssl = GroupSliceLocked(src);
        if (dsl || ssl) ++g_sliceCopies;
    });
}

void STDMETHODCALLTYPE D_Copy(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
    hookprof::Scope prof(hookprof::KCopy);
    void* caller = _ReturnAddress();
    dst = MapRes(c, dst, "CopyResource", caller);
    src = MapRes(c, src, "CopyResource", caller);
    if (Watching()) {
        ObserveRes(c, Write, "CopyResource", dst, caller);
        ObserveRes(c, Read, "CopyResource", src, caller);
    }
    UINT dsl = 0, ssl = 0;
    GroupSlices(c, dst, src, dsl, ssl);
    mvrpass::NoteCopy(c, dst, UINT_MAX);
    if (CopySlice0(c, dst, src, dsl, ssl, caller)) return;
    hookprof::Orig o;
    o_copy(c, dst, src);
}
// B20 K5 (spec-compliant resolve): in a group whose clone of `src` is one of its slices (outer's slice 0 in the corner,
// focus's slice 1, focus R's twin slice 2): that slice and its corner (w x h). False: not such a source.
bool SliceResolveLocked(ID3D11Resource* src, UINT& slice, uint32_t& w, uint32_t& h) {
    if (g_right)
        if (auto it = g_rights.find(src); it != g_rights.end() && it->second.slice) {
            slice = it->second.slice;
            w = it->second.w;
            h = it->second.h;
            return true;
        }
    if (g_live.load(std::memory_order_relaxed) != LiveSwap || !g_swapped) return false;
    ID3D11Texture2D* u = nullptr;
    const Tex* tp = SliceTexLocked(src, u);
    if (!tp) return false;
    const Tex& t = *tp;
    if (KindOf(g_cur) == Outer && t.oslice) {
        slice = 0;
        w = t.osw;
        h = t.osh;
        return true;
    }
    if (const UINT s = SliceOfLocked(t, g_cur, u, TwinNowLocked(t, u))) {
        slice = s;
        w = t.sw;
        h = t.sh;
        if ((ID3D11Resource*)u != t.res) {  // B20 K5b with DLSS SR: the scene clone's array, whole slices
            const D3D11_TEXTURE2D_DESC d = DescOf(u);
            w = d.Width;
            h = d.Height;
        }
        return true;
    }
    return false;
}
void STDMETHODCALLTYPE D_Resolve(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, ID3D11Resource* src, UINT ss,
                                 DXGI_FORMAT f) {
    hookprof::Scope prof(hookprof::KCopy);
    void* caller = _ReturnAddress();
    dst = MapRes(c, dst, "ResolveSubresource", caller);
    src = MapRes(c, src, "ResolveSubresource", caller);
    mvrpass::NoteCopy(c, dst, ds);
    if (Watching()) {
        ObserveRes(c, Write, "ResolveSubresource", dst, caller);
        ObserveRes(c, Read, "ResolveSubresource", src, caller);
    }
    // B20 K5: a slice clone's array resolved as the game's single texture: its slice of the group (the call alone would
    // see slice 0, and D3D11 resolves only equal sizes: outer's corner is smaller than the array).
    UINT slice = 0;
    uint32_t w = 0, h = 0;
    ID3D11Texture2D* tmp = nullptr;
    bool sliced = false;
    if (!t_internal && c == g_imm && src && dst && SliceArrayFast(src))
        Protect("ResolveSubresource (slice)", [&] {
            std::lock_guard lock(g_cm);
            if (!SliceResolveLocked(src, slice, w, h)) return;
            const D3D11_TEXTURE2D_DESC sd = DescOfRes(src), dd = DescOfRes(dst);
            const UINT mip = sd.MipLevels ? ss % sd.MipLevels : 0;
            const UINT dmip = dd.MipLevels ? ds % dd.MipLevels : 0;
            sliced = true;
            ++g_sliceResolves;
            if (MipSize(sd.Width, mip) == MipSize(dd.Width, dmip) && MipSize(sd.Height, mip) == MipSize(dd.Height, dmip))
                return;  // the slice whole: a resolve of its subresource
            D3D11_TEXTURE2D_DESC td = sd;
            td.Width = MipSize(sd.Width, mip);
            td.Height = MipSize(sd.Height, mip);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = f;
            td.SampleDesc = {1, 0};
            td.BindFlags = 0;
            td.MiscFlags = 0;
            td.CPUAccessFlags = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            for (ID3D11Texture2D* e : g_resolveTmp) {
                const D3D11_TEXTURE2D_DESC ed = DescOf(e);
                if (ed.Width == td.Width && ed.Height == td.Height && ed.Format == td.Format) tmp = e;
            }
            if (!tmp) {
                ID3D11Device* dev = nullptr;
                c->GetDevice(&dev);
                if (dev && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tmp)) && tmp) {
                    if (g_resolveTmp.size() >= 4) {
                        g_grave.push_back(g_resolveTmp.front());
                        g_resolveTmp.erase(g_resolveTmp.begin());
                    }
                    g_resolveTmp.push_back(tmp);
                } else {
                    tmp = nullptr;
                    sliced = false;  // as the game asked (the driver's own handling of the sizes)
                    ++g_sliceResolveFails;
                }
                if (dev) dev->Release();
            }
        });
    if (sliced) {
        const D3D11_TEXTURE2D_DESC sd = DescOfRes(src);
        const UINT mip = sd.MipLevels ? ss % sd.MipLevels : 0;
        const UINT sub = D3D11CalcSubresource(mip, slice, sd.MipLevels);
        hookprof::Orig o;
        t_internal = true;
        if (!tmp) {
            o_resolve(c, dst, ds, src, sub, f);
        } else {
            o_resolve(c, tmp, 0, src, sub, f);
            const D3D11_TEXTURE2D_DESC dd = DescOfRes(dst);
            const UINT dmip = dd.MipLevels ? ds % dd.MipLevels : 0;
            const D3D11_BOX box{0, 0, 0, std::min(MipSize(w, mip), MipSize(dd.Width, dmip)),
                                std::min(MipSize(h, mip), MipSize(dd.Height, dmip)), 1};
            o_copyRegion(c, dst, ds, 0, 0, 0, tmp, 0, &box);
        }
        t_internal = false;
        return;
    }
    hookprof::Orig o;
    o_resolve(c, dst, ds, src, ss, f);
}
void STDMETHODCALLTYPE D_ClearRtv(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) {
    hookprof::Scope prof(hookprof::KClear);
    v = MapView(c, v, "ClearRenderTargetView", _ReturnAddress());
    if (Watching()) ObserveViews(c, Write, "ClearRenderTargetView", &v, 1, _ReturnAddress());
    v = mvrpass::MapClear(c, v, col);  // MVR gate B7: its copy during the test run
    hookprof::Orig o;
    o_clearRtv(c, v, col);
}
void STDMETHODCALLTYPE D_ClearDsv(ID3D11DeviceContext* c, ID3D11DepthStencilView* v, UINT f, FLOAT d, UINT8 s) {
    hookprof::Scope prof(hookprof::KClear);
    v = MapView(c, v, "ClearDepthStencilView", _ReturnAddress());
    if (Watching()) ObserveViews(c, Write, "ClearDepthStencilView", &v, 1, _ReturnAddress());
    v = mvrpass::MapClear(c, v, f, d, s);
    hookprof::Orig o;
    o_clearDsv(c, v, f, d, s);
}
void STDMETHODCALLTYPE D_ClearUavU(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* v, const UINT val[4]) {
    hookprof::Scope prof(hookprof::KClear);
    v = MapView(c, v, "ClearUnorderedAccessViewUint", _ReturnAddress());
    if (Watching()) ObserveViews(c, Write, "ClearUnorderedAccessViewUint", &v, 1, _ReturnAddress());
    hookprof::Orig o;
    o_clearUavU(c, v, val);
}
void STDMETHODCALLTYPE D_ClearUavF(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* v, const FLOAT val[4]) {
    hookprof::Scope prof(hookprof::KClear);
    v = MapView(c, v, "ClearUnorderedAccessViewFloat", _ReturnAddress());
    if (Watching()) ObserveViews(c, Write, "ClearUnorderedAccessViewFloat", &v, 1, _ReturnAddress());
    hookprof::Orig o;
    o_clearUavF(c, v, val);
}
void STDMETHODCALLTYPE D_Mips(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v) {
    hookprof::Scope prof(hookprof::KCopy);
    v = MapView(c, v, "GenerateMips", _ReturnAddress());
    if (Watching()) ObserveViews(c, Write, "GenerateMips", &v, 1, _ReturnAddress());
    hookprof::Orig o;
    o_mips(c, v);
}
// DLSS SR: the viewports `in` for the bound target after the scene phase; true when one of them was changed (into
// `out`). A viewport at (0, 0) of the render size's fraction becomes that fraction of the view size (the post set's, or
// the game's) when that is the bound target's size.
bool PostFixLocked(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* in, D3D11_VIEWPORT* out, void* caller) {
    n = std::min(n, kMaxViewports);
    if (!n || !in) return false;
    const SetState& sc = g_set[SceneOf(g_kind)];
    const SetState& po = g_set[g_kind];
    const uint32_t rw = sc.w, rh = sc.h;
    const uint32_t pw = po.wanted ? po.w : g_gameW, ph = po.wanted ? po.h : g_gameH;
    if (!rw || !rh || !pw || !ph) return false;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(1, &rtv, &dsv);
    void* v = rtv ? (void*)rtv : (void*)dsv;
    uint32_t tw = 0, th = 0;
    char what[160];
    const bool sized = v && TargetSize(v, tw, th, what, sizeof(what));
    if (rtv) rtv->Release();
    if (dsv) dsv->Release();
    if (!sized) return false;
    bool fixed = false;
    for (UINT i = 0; i < n; ++i) {
        out[i] = in[i];
        float ow = 0, oh = 0;
        const D3D11_VIEWPORT& p = in[i];
        if (p.TopLeftX != 0 || p.TopLeftY != 0 || !MapSize(rw, rh, pw, ph, p.Width, p.Height, ow, oh)) continue;
        if (fabsf(ow - (float)tw) > 1.5f || fabsf(oh - (float)th) > 1.5f || (p.Width == ow && p.Height == oh)) continue;
        out[i].Width = ow;
        out[i].Height = oh;
        fixed = true;
    }
    if (!fixed) return false;
    ++g_postVpFixed;
    if (g_postVpCallers.size() < (size_t)kMaxCallerLogs &&
        std::find(g_postVpCallers.begin(), g_postVpCallers.end(), caller) == g_postVpCallers.end()) {
        g_postVpCallers.push_back(caller);
        Log("Clones: SR: %s viewport %.0f x %.0f after the TAA resolve on %s, from %s; set to %.0f x %.0f",
            kSetNames[g_kind], in[0].Width, in[0].Height, what, caller ? Where(caller).c_str() : "the state bound at the scene's end", out[0].Width,
            out[0].Height);
    }
    return true;
}

// DLSS SR: with the post set in, a viewport after the scene phase also gets the post set's own check (as asked).
void PostApplyLocked(UINT n, const D3D11_VIEWPORT* vps, void* caller) {
    g_vpN = std::min(n, kMaxViewports);
    if (g_vpN && vps) memcpy(g_vpWant, vps, sizeof(D3D11_VIEWPORT) * g_vpN);
    ApplyViewportsLocked(caller, true);
}

// DLSS SR: the viewports bound now, checked again (after a target bind or the scene's end).
void PostRefixLocked(ID3D11DeviceContext* c, void* caller) {
    if (!o_rsVp) return;
    D3D11_VIEWPORT cur[kMaxViewports], eff[kMaxViewports];
    UINT n = kMaxViewports;
    c->RSGetViewports(&n, cur);
    if (!PostFixLocked(c, n, cur, eff, caller)) return;
    if (g_swapped) {
        PostApplyLocked(n, eff, caller);
        return;
    }
    t_internal = true;
    o_rsVp(c, n, eff);
    t_internal = false;
}

// Fast path: one atomic load unless clones are in.
void STDMETHODCALLTYPE D_RSSetViewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* vps) {
    hookprof::Scope prof(hookprof::KViewports);
    if (mvrpass::TaskMapOn() && !t_internal && c == g_imm) mvrpass::TaskMapViewports(c, n, vps, _ReturnAddress());
    if (g_postVp.load(std::memory_order_relaxed) && !t_internal && c == g_imm) {
        D3D11_VIEWPORT eff[kMaxViewports];
        bool fixed = false, done = false;
        void* caller = _ReturnAddress();
        Protect("RSSetViewports (SR)", [&] {
            std::lock_guard lock(g_cm);
            fixed = PostFixLocked(c, n, vps, eff, caller);
            if (g_swapped) {  // the post set is in (quad views): its viewport check too, which sets them
                PostApplyLocked(fixed ? std::min(n, kMaxViewports) : n, fixed ? eff : vps, caller);
                done = true;
            }
        });
        if (done) return;
        hookprof::Orig o;
        o_rsVp(c, fixed ? std::min(n, kMaxViewports) : n, fixed ? eff : vps);
        return;
    }
    if (!g_vpActive.load(std::memory_order_relaxed) || t_internal || c != g_imm) {
        D3D11_VIEWPORT mapped[kMaxViewports];
        if (!t_internal && n && n <= kMaxViewports && vps) {  // B20 K2 (no clones in: not expected in that layout)
            memcpy(mapped, vps, sizeof(D3D11_VIEWPORT) * n);
            if (mvrpass::MapViewports(c, n, mapped, _ReturnAddress())) vps = mapped;
        }
        hookprof::Orig o;
        o_rsVp(c, n, vps);
        return;
    }
    void* caller = _ReturnAddress();
    bool done = false;
    Protect("RSSetViewports", [&] {
        std::lock_guard lock(g_cm);
        if (!g_swapped) return;
        g_vpN = std::min(n, kMaxViewports);
        if (g_vpN && vps) memcpy(g_vpWant, vps, sizeof(D3D11_VIEWPORT) * g_vpN);
        ApplyViewportsLocked(caller, true);
        done = true;
    });
    if (!done) {
        hookprof::Orig o;
        o_rsVp(c, n, vps);
    }
}

// ---------------------------------------------------------------- engine detours

using Fn4 = void*(__fastcall*)(void*, void*, void*, void*);
Fn4 o_createTex = nullptr, o_createRt = nullptr, o_texDtor = nullptr, o_rtDtor = nullptr;

void NoteCreated(void* obj, bool rt) {
    if (!obj || g_failed) return;
    Protect("factory", [&] {
        std::lock_guard lock(g_cm);
        if (g_pending.size() < kMaxPending) g_pending[(uint8_t*)obj] = rt;
    });
}

void NoteDestroyed(void* obj, bool rt) {
    if (!obj) return;
    Protect("destructor", [&] {
        std::lock_guard lock(g_cm);
        DestroyLocked((uint8_t*)obj, rt);
    });
}

void NoteDevice(void* dev) {
    if (!dev || dev == g_dev || g_failed) return;
    Protect("device", [&] {
        std::lock_guard lock(g_cm);
        if (g_dev && !g_devLogged) {
            g_devLogged = true;
            Log("Clones: engine device changed %p -> %p (logged once)", (void*)g_dev, dev);
        }
        g_dev = (uint8_t*)dev;
    });
}

void* __fastcall D_CreateTexture(void* dev, void* spec, void* ctx, void* d) {
    NoteDevice(dev);
    void* r = o_createTex(dev, spec, ctx, d);
    NoteCreated(r, false);
    return r;
}

void* __fastcall D_CreateRenderTarget(void* dev, void* spec, void* ctx, void* d) {
    void* r = o_createRt(dev, spec, ctx, d);
    NoteCreated(r, true);
    return r;
}

// The originals go back before the engine releases the object's views.
void* __fastcall D_TextureDtor(void* obj, void* b, void* c, void* d) {
    NoteDestroyed(obj, false);
    return o_texDtor(obj, b, c, d);
}

void* __fastcall D_RenderTargetDtor(void* obj, void* b, void* c, void* d) {
    NoteDestroyed(obj, true);
    return o_rtDtor(obj, b, c, d);
}

void ReleaseGraveLocked() {
    for (IUnknown* u : g_grave) u->Release();
    g_grave.clear();
}

// The immediate context's vtable lives on the heap (a copy per context), but the device's lies in the runtime's module,
// like the views' and textures' (d3d11.dll, or a wrapper such as RenderDoc that wraps all of them).
void SetD3DModule(ID3D11DeviceContext* imm) {
    HMODULE mod = nullptr;
    MODULEINFO mi{};
    ID3D11Device* dev = nullptr;
    imm->GetDevice(&dev);
    void* vt = dev ? *(void**)dev : nullptr;
    if (dev) dev->Release();
    if (vt &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)vt, &mod) &&
        GetModuleInformation(GetCurrentProcess(), mod, &mi, sizeof(mi))) {
        g_d3dLo = (uintptr_t)mi.lpBaseOfDll;
        g_d3dHi = g_d3dLo + mi.SizeOfImage;
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(mod, path, MAX_PATH);
        Log("Clones: D3D11 objects recognized by their vtables in %s", Narrow(fs::path(path).filename().wstring()).c_str());
    } else {
        Log("Clones: module of the D3D11 device vtable not found (error %lu); no clones", GetLastError());
    }
}

void LogProofLocked(Set si) {
    const SetState& s = g_set[si];
    const uint64_t leaks = s.leakReads + s.leakWrites;
    char detail[160];
    size_t n = 0;
    for (int i = 0; i < kProofDetail; ++i)
        n += snprintf(detail + n, sizeof(detail) - n, "%s%llu", i ? " " : "", (unsigned long long)s.detail[i]);
    Log("Clones: proof for %s over %d groups: %llu binds and copies of clones (%llu of them by the bind fix), %llu "
        "reads and %llu writes of the originals of its clones (first %d groups: %s) (%s)",
        kSetNames[si], kProofGroups, (unsigned long long)s.cloneUses, (unsigned long long)s.fixed,
        (unsigned long long)s.leakReads, (unsigned long long)s.leakWrites, kProofDetail, detail,
        leaks ? "LEAKS: the engine reaches those originals other than through the swapped fields"
              : "0 expected, ok: its groups render into the clones");
}

}  // namespace

// ---------------------------------------------------------------- public

bool InstallEngineHooks() {
    if (!hooks::Ready(Module::Clones)) {
        Log("Clones: off on this game build (%s; see the Resolve lines)", hooks::Lacks(Module::Clones).c_str());
        std::lock_guard lock(g_cm);
        g_failed = true;
        g_phase = Failed;
        return false;
    }
    g_devRtSize = hooks::Value(Id::DevRtSize);
    g_devStride = hooks::Value(Id::DevRtStride);
    g_devDirty = hooks::Value(Id::DevRtDirty);
    g_devPost = hooks::Value(Id::DevPost);
    bool ok = true;
    ok &= hooks::Create(Id::TextureDtor, (void*)D_TextureDtor, (void**)&o_texDtor);
    ok &= hooks::Create(Id::RenderTargetDtor, (void*)D_RenderTargetDtor, (void**)&o_rtDtor);
    // Without both destructors an object could be freed with the clones in it: no factory hooks then.
    if (ok) {
        ok &= hooks::Create(Id::CreateTexture, (void*)D_CreateTexture, (void**)&o_createTex);
        ok &= hooks::Create(Id::CreateRenderTarget, (void*)D_CreateRenderTarget, (void**)&o_createRt);
    }
    std::lock_guard lock(g_cm);
    g_installed = ok;
    if (!ok) {
        g_failed = true;
        g_phase = Failed;
    }
    Log("Clones: engine factory and destructor hooks %s", ok ? "installed" : "INCOMPLETE; no clones");
    return ok;
}

void InstallD3DHooks(ID3D11DeviceContext* imm) {
    if (!imm || g_d3dHooked) return;
    Protect("InstallD3DHooks", [&] {
        std::lock_guard lock(g_cm);
        g_imm = imm;
        SetD3DModule(imm);
        // ID3D11DeviceContext vtable slots (d3d11.h order).
        struct H {
            int slot;
            void* detour;
            void** orig;
            const char* name;
        } const hs[] = {
            {8, (void*)D_PSSetSrv, (void**)&o_psSrv, "PSSetShaderResources"},
            {25, (void*)D_VSSetSrv, (void**)&o_vsSrv, "VSSetShaderResources"},
            {31, (void*)D_GSSetSrv, (void**)&o_gsSrv, "GSSetShaderResources"},
            {34, (void*)D_OMSetRtUav, (void**)&o_omUav, "OMSetRenderTargetsAndUnorderedAccessViews"},
            {44, (void*)D_RSSetViewports, (void**)&o_rsVp, "RSSetViewports"},
            {46, (void*)D_CopyRegion, (void**)&o_copyRegion, "CopySubresourceRegion"},
            {47, (void*)D_Copy, (void**)&o_copy, "CopyResource"},
            {50, (void*)D_ClearRtv, (void**)&o_clearRtv, "ClearRenderTargetView"},
            {51, (void*)D_ClearUavU, (void**)&o_clearUavU, "ClearUnorderedAccessViewUint"},
            {52, (void*)D_ClearUavF, (void**)&o_clearUavF, "ClearUnorderedAccessViewFloat"},
            {53, (void*)D_ClearDsv, (void**)&o_clearDsv, "ClearDepthStencilView"},
            {54, (void*)D_Mips, (void**)&o_mips, "GenerateMips"},
            {57, (void*)D_Resolve, (void**)&o_resolve, "ResolveSubresource"},
            {67, (void*)D_CSSetSrv, (void**)&o_csSrv, "CSSetShaderResources"},
            {68, (void*)D_CSSetUav, (void**)&o_csUav, "CSSetUnorderedAccessViews"},
        };
        bool ok = g_d3dLo != 0;
        for (const H& h : hs)
            if (ok) ok &= ctxhooks::Create(imm, h.slot, h.detour, h.orig, h.name);
        g_d3dHooked = true;
        if (!ok) {
            // A hook may be in place already; it only observes while no clones are in, so it stays, but nothing is
            // learned or cloned.
            g_failed = true;
            g_phase = Failed;
        }
        Log("Clones: D3D11 hooks %s (15 context methods: observation in learning and proof groups, bind fix in eye "
            "groups and the bound target and viewport while clones are in)",
            ok ? "installed" : "INCOMPLETE; no clones");
        // The view cache needs to see every view made (a released view's address reused); without it the generation
        // cache (kMapGen) takes its place.
        ID3D11Device* dev = nullptr;
        imm->GetDevice(&dev);
        bool dok = dev != nullptr;
        if (dev) {
            void** dvt = *(void***)dev;
            void* const base[] = {dvt[7], dvt[8], dvt[9], dvt[10]};
            dok = hooks::CreateAt(base[0], (void*)D_CreateSrv, (void**)&o_createSrv, "CreateShaderResourceView") &&
                  hooks::CreateAt(base[1], (void*)D_CreateUav, (void**)&o_createUav, "CreateUnorderedAccessView") &&
                  hooks::CreateAt(base[2], (void*)D_CreateRtv, (void**)&o_createRtv, "CreateRenderTargetView") &&
                  hooks::CreateAt(base[3], (void*)D_CreateDsv, (void**)&o_createDsv, "CreateDepthStencilView");
            // A slot whose code is one of the functions above is covered by that hook already.
            auto hook1 = [&](void* t, void* detour, void** orig, const char* name) {
                return std::find(std::begin(base), std::end(base), t) != std::end(base) ||
                       hooks::CreateAt(t, detour, orig, name);
            };
            ID3D11Device3* d3 = nullptr;
            if (dok && SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&d3)) && d3) {
                void** vt3 = *(void***)d3;
                dok = hook1(vt3[57], (void*)D_CreateSrv1, (void**)&o_createSrv1, "CreateShaderResourceView1") &&
                      hook1(vt3[58], (void*)D_CreateUav1, (void**)&o_createUav1, "CreateUnorderedAccessView1") &&
                      hook1(vt3[59], (void*)D_CreateRtv1, (void**)&o_createRtv1, "CreateRenderTargetView1");
                d3->Release();
            }
            dev->Release();
        }
        g_devHooked = dok;
        if (!dok && g_mapMode.load() >= kMapViews) g_mapMode = kMapGen;
        UpdateFastBit();
        Log("Clones: device view hooks %s (%s)", dok ? "installed" : "INCOMPLETE",
            dok ? "the view cache drops a view's entry when a view is made at its address"
                : "no view cache: clones_map_cache 2 and 3 work as 1");
    });
}

// A post set wants clones when its size differs from the game's, focus's also with SetFocusOwn; a scene set (DLSS SR)
// when its size differs from its kind's view size (the post set's when that wants clones, else the game's).
void UpdateWantedLocked() {
    for (int s = 0; s < 2; ++s) {
        SetState& p = g_set[s];
        p.wanted = g_gameW && g_gameH && p.w && p.h && (p.w != g_gameW || p.h != g_gameH);
        // B20 K4: focus at the game's size with outer smaller gets the identity set (BuildSetLocked) for focus R's twins.
        if (s == Focus && !p.wanted && g_identityWanted && !g_stereo && g_set[Outer].wanted && p.w && p.h) p.wanted = true;
        if (s == Focus && !p.wanted && g_ownWanted && !g_stereo && p.w && p.h) p.wanted = true;
        const bool identity = s == Focus && p.wanted && p.w == g_gameW && p.h == g_gameH && !g_ownWanted;
        SetState& sc = g_set[SceneOf((Set)s)];
        const uint32_t vw = p.wanted && !identity ? p.w : g_gameW, vh = p.wanted && !identity ? p.h : g_gameH;
        sc.wanted = g_sr && vw && vh && sc.w && sc.h && (sc.w != vw || sc.h != vh);
    }
}

void SetSizes(uint32_t gameW, uint32_t gameH, uint32_t outerW, uint32_t outerH, uint32_t focusW, uint32_t focusH) {
    Protect("SetSizes", [&] {
        std::lock_guard lock(g_cm);
        const bool gameChanged = gameW != g_gameW || gameH != g_gameH;
        const uint32_t sizes[2][2] = {{outerW, outerH}, {focusW, focusH}};
        bool changed = gameChanged;
        for (int s = 0; s < 2; ++s) changed |= g_set[s].w != sizes[s][0] || g_set[s].h != sizes[s][1];
        if (!changed) return;
        DropClonesLocked();
        g_gameW = gameW;
        g_gameH = gameH;
        for (int s = 0; s < 2; ++s) {
            g_set[s].w = sizes[s][0];
            g_set[s].h = sizes[s][1];
        }
        UpdateWantedLocked();
        if (gameChanged) {
            // Listed under the old size: dropped (a new size comes with a new render target pool).
            RestoreArraysLocked();
            g_tex.clear();
            g_rt.clear();
            g_byRes.clear();
        }
        g_dirty = true;
    });
}

void OnFrameStart(ID3D11DeviceContext* imm, bool enabled) {
    Protect("frame start", [&] {
        std::lock_guard lock(g_cm);
        ++g_frame;
        g_watch = false;
        g_postVp = false;
        g_groupNo = 0;
        g_srGroup = false;
        SetLive(LiveOff);
        g_outerDrawn = false;
        g_inGroup = false;
        if (g_swapped) {
            ++g_c.lateRestores;
            RestoreLocked(g_imm);
        }
        ReleaseGraveLocked();
        if (!g_installed || g_failed) {
            g_pending.clear();
            return;
        }
        if (imm && g_imm && imm != g_imm) {
            Log("Clones: D3D11 context changed; clones dropped");
            g_imm = imm;
            g_dirty = true;
        }
        if (enabled != g_enabled) {
            g_enabled = enabled;
            Log("Clones: %s", enabled ? "ON (views in their own size render into their own targets)"
                                      : "OFF (outer and focus share the game-size targets)");
            if (enabled && g_phase == Ready)
                for (SetState& s : g_set) StartProofLocked(s);
        }
        ProcessPendingLocked();
        CheckArraysLocked();
        if (g_gameW && g_d3dLo && (g_dirty || g_phase == Waiting || g_phase == Failed)) {
            const bool wasFailed = g_phase == Failed;
            if (g_dirty || !wasFailed)
                ResetLocked(g_phase == Waiting ? "first list" : g_srTurnedOn ? "DLSS SR turned on" : "list changed");
            g_dirty = false;
            g_srTurnedOn = false;
        }
        // Issue #10: a target the learning missed was bound in a group with clones.
        if (g_missed) {
            if (g_phase == Ready) RelearnLocked();
            g_missed = 0;
        }
        // B17: arrays asked for go into the engine objects; clones made from the old views are made again from the new
        // ones (what was learned stays, so they are made below in this frame start).
        const auto grows = [] {
            for (const ArrWant& w : g_arrWant)
                if (IsArrayFast(w.res)) return true;
            return false;
        };
        bool putBack = false;
        if (imm && grows()) {
            if (g_phase == Ready) DropClonesLocked();
            putBack = PutBackSmallArraysLocked(imm);
        }
        if (!g_arrWant.empty() && imm && (BuildArraysLocked(imm) || putBack) && g_phase == Ready) {
            DropClonesLocked();
            g_phase = Learning;
            Log("Clones: B17: clones made again on the two-slice arrays' views");
        }
        // B20 K5b with DLSS SR: focus scene clones asked for as three-slice arrays: the clones are made again (what was
        // learned stays).
        if (g_sceneWantPending && g_phase == Ready && !g_dirty) {
            int n = 0;
            for (auto& [obj, t] : g_tex) n += t.sceneSlicesWanted && !t.sslice ? 1 : 0;
            DropClonesLocked();
            g_phase = Learning;
            Log("Clones: B20 K5b: clones made again with %d focus scene clones as three-slice arrays (DLSS SR)", n);
        }
        g_sceneWantPending = false;
        if (g_ltFullPending && g_phase == Ready && !g_dirty) {
            DropClonesLocked();
            g_phase = Learning;
            Log("Clones: clones made again with focus's live track map at %s", g_ltFull ? "the game's size" : "its size");
        }
        g_ltFullPending = false;
        // S1 (stereo): no focus groups; the focus set is not wanted there.
        const bool focusDone = g_set[Focus].learned >= kLearnGroups || g_stereo;  // stereo: no focus groups
        if (g_phase == Learning && g_set[Outer].learned >= kLearnGroups && focusDone && g_enabled && imm)
            BuildLocked(imm);
        if (g_phase == Ready && !g_dirty && g_twinPending && imm) BuildTwinsLocked(imm);
        if (g_right) {  // a group that did not end
            TranslateLocked(g_imm, g_rightBack);
            g_right = false;
            StateChanged();
        }
        if (g_phase == Ready && !g_dirty && !g_rightWant.empty() && imm) BuildRightsLocked(imm);
        // The view cache outlives the groups: any change of the lists here starts a new generation, also one whose
        // own steps missed it.
        uint64_t sig = (uint64_t)g_phase * 0x9E3779B97F4A7C15ull;
        auto mix = [&](size_t n) { sig = (sig ^ n) * 0x100000001B3ull; };
        mix(g_tex.size());
        mix(g_byRes.size());
        mix(g_byClone.size());
        mix(g_twin.size());
        mix(g_arrs.size());
        mix(g_arrView.size());
        mix(g_lazyFailed.size());
        mix(g_rights.size());
        mix(g_rightFwd.size());
        for (const SetState& s : g_set) {
            mix(s.fwd.size());
            mix(s.back.size());
            mix(s.entries.size());
        }
        if (sig != g_contentSig) {
            g_contentSig = sig;
            MapsChanged();
        }
    });
}

// Set `set` in for the group (its fields checked first). False: a field changed outside its groups (list dirty).
// Outer's size (w x h) in mvrps::kMsDimsSlot when one of outer's clones is slice 0 of an array of the game's
// size (the multisampled forward targets in the corner layout); a clone of outer's own size reads the same either way.
void MsDimsBindLocked(ID3D11DeviceContext* imm, uint32_t w, uint32_t h) {
    if (!imm || !g_msDimsOn.load(std::memory_order_relaxed)) return;
    bool corner = false;
    for (const auto& [obj, t] : g_tex) corner = corner || t.oslice;
    if (!corner) return;
    ID3D11Device* dev = nullptr;
    imm->GetDevice(&dev);
    if (!dev) return;
    if (dev != g_msDimsDev && g_msDimsCb) {
        g_msDimsCb->Release();
        g_msDimsCb = nullptr;
    }
    if (!g_msDimsCb) {
        const uint32_t v[4] = {w, h, dxbc::kMsDimsMagic, 0};
        D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA init = {v, 0, 0};
        if (SUCCEEDED(dev->CreateBuffer(&bd, &init, &g_msDimsCb))) {
            g_msDimsDev = dev;
            g_msDimsWh[0] = w;
            g_msDimsWh[1] = h;
            Log("Clones: multisampled texture size %u x %u for outer's pixel shaders (constant buffer %u; arrays with "
                "outer's clone as slice 0)",
                w, h, mvrps::kMsDimsSlot);
        }
    }
    dev->Release();
    if (!g_msDimsCb) return;
    if (g_msDimsWh[0] != w || g_msDimsWh[1] != h) {
        const uint32_t v[4] = {w, h, dxbc::kMsDimsMagic, 0};
        imm->UpdateSubresource(g_msDimsCb, 0, nullptr, v, 0, 0);
        g_msDimsWh[0] = w;
        g_msDimsWh[1] = h;
    }
    t_msDimsSet = true;
    imm->PSSetConstantBuffers(mvrps::kMsDimsSlot, 1, &g_msDimsCb);
    t_msDimsSet = false;
    g_msDimsIn = true;
    g_msDimsBinds.fetch_add(1, std::memory_order_relaxed);
}

void RightInLocked(ID3D11DeviceContext* imm);  // below
bool SwapInLocked(ID3D11DeviceContext* imm, Set set) {
    SetState& s = g_set[set];
    for (const Entry& e : s.entries) {
        uint64_t cur = 0;
        if (!ReadField(e, cur) || cur != e.orig) {
            ++g_c.changed;
            g_dirty = true;
            if (!s.changedLogged) {
                s.changedLogged = true;
                Log("Clones: a swapped field of object %p (+0x%llX) changed outside the %s groups; no clones until "
                    "the list is watched again",
                    (void*)e.obj, (unsigned long long)(e.addr - e.obj), kSetNames[set]);
            }
            return false;
        }
    }
    const bool fix = Cfg().clonesBindFix;
    g_cur = set;
    g_swapEye = SwapEyeOf(set);  // B20 K4: the focus scene set's twins too
    StateChanged();
    for (const Entry& e : s.entries) WriteField(e, CloneValue(e, g_swapEye));
    g_swapped = true;
    ++g_c.swaps[set];
    if (g_swapEye == 1 && !g_twin.empty()) ++g_c.twinSwaps;
    g_c.devSizes += MapDeviceSizes(g_gameW, g_gameH, s.w, s.h);
    g_c.postSizes += MapPostSize(g_gameW, g_gameH, s.w, s.h);
    g_bound = TranslateLocked(imm, s.fwd, g_swapEye);
    if (g_right) RightInLocked(imm);
    // The viewport the engine set last, checked against the bound target.
    g_vpN = 0;
    if (imm) {
        imm->RSGetViewports(&g_vpN, nullptr);  // the number bound
        g_vpN = std::min(g_vpN, kMaxViewports);
        if (g_vpN) imm->RSGetViewports(&g_vpN, g_vpWant);
    }
    memcpy(g_vpSet, g_vpWant, sizeof(D3D11_VIEWPORT) * g_vpN);
    g_vpSetN = g_vpN;
    if (g_vpN) ApplyViewportsLocked(nullptr, false);
    g_vpActive = true;
    g_watch = s.proofLeft > 0 && g_d3dHooked;
    SetLive(fix ? LiveSwap : LiveOff);
    if (set == Outer) MsDimsBindLocked(imm, s.w, s.h);
    return true;
}

// The bound views of textures with a copy of outer R's become the copies'.
void RightInLocked(ID3D11DeviceContext* imm) {
    void* bound = TranslateWith(imm, false, [](void* p) { return RightViewLocked(p); });
    if (g_swapped) g_bound = bound;
}

// The proof of `set` counts one more group (at its swap out).
void ProofGroupLocked(Set set) {
    SetState& s = g_set[set];
    if (s.proofLeft <= 0) return;
    ++s.proofGroup;
    if (--s.proofLeft == 0) LogProofLocked(set);
}

void BeginGroup(ID3D11DeviceContext* imm, Set set, bool viewSize) {
    Protect("BeginGroup", [&] {
        std::lock_guard lock(g_cm);
        if (!g_swapped) MsDimsUnbind();  // left from a group that ended without its restore (a fault)
        if (g_failed || g_swapped) return;
        g_inGroup = true;
        g_groupFull = false;
        g_post = false;
        g_postVp = false;
        g_srGroup = false;
        ++g_groupNo;
        g_kind = KindOf(set);
        g_cur = g_kind;
        StateChanged();
        if (g_phase == Learning) {
            g_watch = g_d3dHooked && g_set[g_kind].learned < kLearnGroups;
            UpdateFastBit();
            return;
        }
        // Clones listed but not in this group: the bind fix sends clones back to their originals.
        const bool fix = Cfg().clonesBindFix;
        if (g_phase == Ready && fix && !g_byClone.empty()) SetLive(LiveBack);
        // A list that changed in this frame waits for the frame start (its entries may point to dropped clones).
        if (g_phase != Ready || !g_enabled || g_dirty) return;
        // DLSS SR: the scene set first (SceneEnd puts the post set in at the TAA resolve).
        Set in = g_kind;
        if (!viewSize && g_sr && g_srActive && !g_set[SceneOf(g_kind)].entries.empty()) in = SceneOf(g_kind);
        if (g_set[in].entries.empty()) return;
        g_srGroup = SwapInLocked(imm, in) && in >= OuterScene;
    });
}

void EndGroup(ID3D11DeviceContext* imm) {
    Protect("EndGroup", [&] {
        std::lock_guard lock(g_cm);
        g_watch = false;
        g_post = false;
        SetLive(LiveOff);
        g_postVp = false;
        if (!g_inGroup) return;
        g_inGroup = false;
        // Issue #10: a watched group counts only when its kind wrote a listed texture in the game's size (not a loading
        // frame's group).
        if (g_phase == Learning && g_set[g_kind].learned < kLearnGroups) {
            if (g_groupFull) {
                ++g_set[g_kind].learned;
            } else {
                ++g_learnSkipped[g_kind];
                ++g_c.learnSkipped;
            }
        }
        g_groupFull = false;
        if (g_swapped) {
            const Set was = g_cur;
            RestoreLocked(imm);
            ProofGroupLocked(was);
            // Not the scene set: outer's image after the TAA resolve is in the originals then.
            if (was == Outer) g_outerDrawn = true;
        }
        if (g_outerDrawn && g_phase == Ready && !g_dirty && Cfg().clonesBindFix) SetLive(LiveAfter);
    });
}

void SetStereoSr(bool on) {
    std::lock_guard lock(g_cm);
    g_stereo = on;
    g_sr = on;
    UpdateWantedLocked();
}

void SetSr(bool on) {
    std::lock_guard lock(g_cm);
    const bool turnedOn = on && !g_sr;
    g_sr = on;
    UpdateWantedLocked();
    // From scratch, as in a game started with SR: a texture whose flags stayed from the watching without SR would not
    // count as missed when a scene phase binds it.
    if (turnedOn && g_phase != Waiting) {
        g_dirty = true;
        g_srTurnedOn = true;
    }
}

void SetSrActive(bool on) {
    std::lock_guard lock(g_cm);
    g_srActive = on;
}

void SetSceneSizes(uint32_t outerW, uint32_t outerH, uint32_t focusW, uint32_t focusH) {
    Protect("SetSceneSizes", [&] {
        std::lock_guard lock(g_cm);
        const uint32_t sizes[2][2] = {{outerW, outerH}, {focusW, focusH}};
        bool changed = false;
        for (int k = 0; k < 2; ++k) {
            const SetState& sc = g_set[SceneOf((Set)k)];
            changed |= sc.w != sizes[k][0] || sc.h != sizes[k][1];
        }
        if (!changed) return;
        // A DLSS mode changed while the game runs: what the groups were seen doing does not depend on the size, so the
        // clones are made again at the next frame start without watching the groups first.
        const bool live = g_phase == Ready && !g_dirty && !g_failed;
        if (g_swapped) RestoreLocked(g_imm);
        DropClonesLocked();
        for (int k = 0; k < 2; ++k) {
            g_set[SceneOf((Set)k)].w = sizes[k][0];
            g_set[SceneOf((Set)k)].h = sizes[k][1];
        }
        UpdateWantedLocked();
        if (live && AnyWanted()) {
            g_phase = Learning;
            g_quietBuild = true;
            Log("Clones: DLSS SR: scene sets now outer %u x %u, focus %u x %u; clones made again (what was learned stays)",
                outerW, outerH, focusW, focusH);
        } else {
            g_dirty = true;
        }
    });
}

void MarkTaa(ID3D11DeviceContext* imm) {
    Protect("MarkTaa", [&] {
        std::lock_guard lock(g_cm);
        if (!g_sr || !g_inGroup || g_swapped || g_phase != Learning) return;
        g_post = true;
        UpdateFastBit();
        ID3D11RenderTargetView* rtv = nullptr;
        imm->OMGetRenderTargets(1, &rtv, nullptr);
        if (!rtv) return;
        ID3D11Resource* r = nullptr;
        rtv->GetResource(&r);
        rtv->Release();
        if (!r) return;
        if (auto it = g_byRes.find(r); it != g_byRes.end()) g_tex[it->second].taaOut[g_kind] = true;
        r->Release();
    });
}

int CarryList(ID3D11Texture2D** clone, ID3D11Resource** dest, int max, UINT* srcSlice, UINT* dstSlice) {
    int n = 0;
    Protect("CarryList", [&] {
        std::lock_guard lock(g_cm);
        if (!g_swapped || g_cur < OuterScene) return;
        for (auto& [obj, t] : g_tex)
            if (n < max && Carried(t, g_kind)) {
                // B20 K4: focus R carries from its twin of the scene clone into its twin of the destination (each
                // where it has one: a shared one holds what this eye's scene phase wrote too).
                clone[n] = (ID3D11Texture2D*)ForEye(t.clone[g_cur], g_swapEye);
                dest[n] = (ID3D11Resource*)ForEye(CarryDest(t, g_kind), g_swapEye);
                // B20 K5b: a slice array's slice of this eye (the scene clone's own, or focus's of the engine's array).
                if (srcSlice) srcSlice[n] = SliceOfLocked(t, g_cur, t.clone[g_cur], TwinNowLocked(t, t.clone[g_cur]));
                if (dstSlice) {
                    ID3D11Texture2D* pc = t.clone[g_kind];
                    dstSlice[n] = pc ? SliceOfLocked(t, g_kind, pc, TwinNowLocked(t, pc)) : 0;
                }
                if (g_right) {  // outer R's own copies
                    if (auto it = g_rights.find(clone[n]); it != g_rights.end()) {
                        clone[n] = it->second.tex;
                        if (srcSlice) srcSlice[n] = it->second.slice;
                    }
                    if (auto it = g_rights.find(dest[n]); it != g_rights.end()) {
                        dest[n] = it->second.tex;
                        if (dstSlice) dstSlice[n] = it->second.slice;
                    }
                }
                ++n;
            }
    });
    return n;
}

DXGI_FORMAT TargetViewFormat(ID3D11Resource* tex) {
    DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN;
    if (!tex) return f;
    Protect("TargetViewFormat", [&] {
        std::lock_guard lock(g_cm);
        auto ofTex = [](const Tex& t, ID3D11Resource* r) {
            if (r == t.res) return true;
            for (ID3D11Texture2D* c : t.clone)
                if (c && (ID3D11Resource*)c == r) return true;
            for (ID3D11Texture2D* c : t.twin)
                if (c && (ID3D11Resource*)c == r) return true;
            return false;
        };
        const Tex* owner = nullptr;
        for (auto& [obj, t] : g_tex)
            if (ofTex(t, tex)) {
                owner = &t;
                break;
            }
        if (!owner) return;
        for (const SetState& s : g_set)
            for (const auto& [view, tg] : s.targets) {
                ID3D11RenderTargetView* rtv = nullptr;
                if (FAILED(static_cast<IUnknown*>(view)->QueryInterface(__uuidof(ID3D11RenderTargetView),
                                                                         (void**)&rtv)) ||
                    !rtv)
                    continue;
                ID3D11Resource* r = nullptr;
                rtv->GetResource(&r);
                D3D11_RENDER_TARGET_VIEW_DESC d{};
                rtv->GetDesc(&d);
                rtv->Release();
                const bool mine = r && ofTex(*owner, r);
                if (r) r->Release();
                if (mine) {
                    f = d.Format;
                    return;
                }
            }
    });
    return f;
}

bool SrPostNow() { return g_postVp.load(std::memory_order_relaxed); }

bool SrGroupNow(SrGroup& out) {
    bool in = false;
    Protect("SrGroupNow", [&] {
        std::lock_guard lock(g_cm);
        if (!g_sr || !g_inGroup || !g_srGroup) return;
        const SetState& sc = g_set[SceneOf(g_kind)];
        const SetState& po = g_set[g_kind];
        out.kind = g_kind;
        out.post = g_post;
        out.group = g_groupNo;
        out.rw = sc.w;
        out.rh = sc.h;
        out.ow = po.wanted ? po.w : g_gameW;
        out.oh = po.wanted ? po.h : g_gameH;
        out.gw = g_gameW;
        out.gh = g_gameH;
        in = true;
    });
    return in;
}

bool SceneIn() {
    bool in = false;
    Protect("SceneIn", [&] {
        std::lock_guard lock(g_cm);
        in = g_swapped && g_cur >= OuterScene;
    });
    return in;
}

bool SceneEnd(ID3D11DeviceContext* imm) {
    bool ended = false;
    Protect("SceneEnd", [&] {
        std::lock_guard lock(g_cm);
        if (!g_sr || !g_inGroup || !g_swapped || g_cur < OuterScene) return;
        const Set scene = g_cur;
        RestoreLocked(imm);
        g_cur = g_kind;  // the group's own kind from here on (the post set or the originals)
        g_watch = false;  // the passes after TAA use the view size: no scene leaks to count
        g_post = true;
        UpdateFastBit();
        ProofGroupLocked(scene);
        // The kind's post set when it has clones (focus in quad views), else the originals; views of scene clones the
        // recorded passes still hold go to the originals (and on to the post set's clones) until the group ends.
        bool post = false;
        if (!g_dirty && !g_set[g_kind].entries.empty()) post = SwapInLocked(imm, g_kind);
        if (!post && Cfg().clonesBindFix && !g_byClone.empty()) SetLive(LiveBack);
        if (!post && g_right) RightInLocked(imm);
        g_postVp = true;
        if (imm) PostRefixLocked(imm, nullptr);
        ++g_sceneEnds;
        ended = true;
    });
    return ended;
}

bool MapTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
                ID3D11RenderTargetView** rtvOut, ID3D11DepthStencilView** dsvOut, void* caller) {
    if (!Live(c) || n > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) return false;
    const char* m = "OMSetRenderTargets";
    ID3D11RenderTargetView* const* r = MapViews(c, rtv, n, rtvOut, m, caller);
    if (r != rtvOut)
        for (UINT i = 0; i < n; ++i) rtvOut[i] = rtv ? rtv[i] : nullptr;
    *dsvOut = MapView(c, dsv, m, caller);
    return r == rtvOut || *dsvOut != dsv;
}

void OnOMSetRenderTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv,
                          ID3D11DepthStencilView* dsv, void* caller) {
    if (Watching()) {
        ObserveViews(c, Write, "OMSetRenderTargets", rtv, n, caller);
        ObserveViews(c, Write, "OMSetRenderTargets", &dsv, 1, caller);
        CheckTargets(c, n, rtv, dsv, "OMSetRenderTargets", caller);
    }
    TrackBind(c, n, rtv, dsv, caller);
    if (g_postVp.load(std::memory_order_relaxed) && !t_internal && c == g_imm)
        Protect("bind (S1)", [&] {
            std::lock_guard lock(g_cm);
            PostRefixLocked(c, caller);
        });
}

void* Original(void* res) {
    void* out = res;
    if (!res) return out;
    Protect("Original", [&] {
        std::lock_guard lock(g_cm);
        if (auto it = g_rightBase.find((ID3D11Resource*)res); it != g_rightBase.end()) out = it->second;
        if (auto it = g_byClone.find((ID3D11Resource*)out); it != g_byClone.end()) out = g_tex[it->second].res;
    });
    return out;
}

ID3D11Texture2D* CloneOf(ID3D11Resource* res, Set set) {
    ID3D11Texture2D* out = nullptr;
    if (!res) return out;
    Protect("CloneOf", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || g_phase != Ready || g_dirty) return;
        if (auto it = g_byRes.find(res); it != g_byRes.end()) {
            const Tex& t = g_tex[it->second];
            const int k = TwinSlot(set);
            out = k >= 0 && g_eye == 1 && t.twin[k] ? t.twin[k] : t.clone[set];
        }
    });
    return out;
}

bool WantRight(ID3D11Resource* shared) {
    bool out = false;
    if (!shared) return out;
    Protect("WantRight", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed) return;
        out = true;
        if (g_phase != Ready || g_dirty || g_rights.count(shared)) return;
        out = g_byRes.count(shared) || g_byClone.count(shared);
        if (out && std::find(g_rightWant.begin(), g_rightWant.end(), shared) == g_rightWant.end()) g_rightWant.push_back(shared);
    });
    return out;
}
ID3D11Texture2D* RightOf(ID3D11Resource* shared, UINT* slice) {
    ID3D11Texture2D* out = nullptr;
    if (slice) *slice = 0;
    if (!shared) return out;
    Protect("RightOf", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || g_phase != Ready || g_dirty) return;
        const auto it = g_rights.find(shared);
        if (it == g_rights.end()) return;
        out = it->second.tex;
        if (slice) *slice = it->second.slice;
    });
    return out;
}
void SetRight(ID3D11DeviceContext* imm, bool on) {
    Protect("SetRight", [&] {
        std::lock_guard lock(g_cm);
        if (on == g_right || !imm || imm != g_imm || (on && (g_failed || g_rights.empty()))) return;
        if (on) {
            g_right = true;
            StateChanged();
            RightInLocked(imm);
            ++g_rightIns;
        } else {
            void* bound = TranslateLocked(imm, g_rightBack);
            g_right = false;
            StateChanged();
            if (g_swapped) g_bound = bound;
        }
    });
}
bool RightIn() { return g_right.load(std::memory_order_relaxed); }
void DropRight() {
    Protect("DropRight", [&] {
        std::lock_guard lock(g_cm);
        if (g_right) TranslateLocked(g_imm, g_rightBack);
        DropRightsLocked();
    });
}

int FocusEye() {
    std::lock_guard lock(g_cm);
    return g_eye;
}
void SetFocusEye(int eye) {
    std::lock_guard lock(g_cm);
    g_eye = eye == 1 ? 1 : 0;
}

void WantTwin(ID3D11Resource* original, bool view) {
    if (!original) return;
    Protect("WantTwin", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || g_phase != Ready || g_dirty) return;
        auto it = g_byRes.find(original);
        if (it == g_byRes.end()) return;
        Tex& t = g_tex[it->second];
        const int k = view ? (t.clone[Focus] ? 0 : -1) : FocusTwinSlotLocked(t);
        if (k < 0 || t.twin[k] || t.twinWanted[k]) return;
        t.twinWanted[k] = true;
        g_twinPending = true;
    });
}

bool HasTwin(ID3D11Resource* original, bool view) {
    bool out = false;
    if (!original) return out;
    Protect("HasTwin", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || g_phase != Ready || g_dirty) return;
        if (auto it = g_byRes.find(original); it != g_byRes.end()) {
            const Tex& t = g_tex[it->second];
            const int k = view ? 0 : FocusTwinSlotLocked(t);
            out = k >= 0 && t.twin[k] != nullptr;
        }
    });
    return out;
}

void WantArray(ID3D11Resource* original, UINT slices, bool outerSlice) {
    if (!original || IsArrayFast(original)) return;
    Protect("WantArray", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || !g_installed || g_arrRes.count(original) || !g_byRes.count(original)) return;
        if ((int)(g_arrs.size() + g_arrWant.size()) >= kMaxArrays) return;
        for (const ArrWant& w : g_arrWant)
            if (w.res == original) return;
        g_arrWant.push_back({original, slices, outerSlice});
    });
}

void WantFourSlices(ID3D11Resource* original, bool ownClones) {
    if (!original) return;
    Protect("WantFourSlices", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || !g_installed || g_arrRes.count(original) || !g_byRes.count(original)) return;
        bool array = false;
        for (const ArrRec& a : g_arrs)
            if ((ID3D11Resource*)a.arr == original) {
                if (DescOf(a.arr).ArraySize >= 4 && a.scratch == ownClones) return;
                array = true;
            }
        for (ArrWant& w : g_arrWant)
            if (w.res == original) {
                w.slices = 4;
                w.scratch = ownClones;
                return;
            }
        if (!array && (int)(g_arrs.size() + g_arrWant.size()) >= kMaxArrays) return;
        g_arrWant.push_back({original, 4, false, ownClones});
    });
}
bool IsScratchArray(ID3D11Resource* res) {
    if (!res || !g_arrOn.load(std::memory_order_acquire)) return false;
    for (const auto& p : g_scratchList)
        if (p.load(std::memory_order_relaxed) == res) return true;
    return false;
}

void WantSceneSlices(ID3D11Resource* original) {
    if (!original) return;
    Protect("WantSceneSlices", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || g_phase != Ready || g_dirty) return;
        auto it = g_byRes.find(original);
        if (it == g_byRes.end()) return;
        Tex& t = g_tex[it->second];
        if (t.sceneSlicesWanted || t.sslice || !t.clone[FocusScene]) return;
        int n = 0;
        for (auto& [obj, x] : g_tex) n += x.sceneSlicesWanted ? 1 : 0;
        if (n >= kMaxArrays) return;
        t.sceneSlicesWanted = true;
        g_sceneWantPending = true;
    });
}

bool OuterSlice(ID3D11Resource* res, uint32_t* w, uint32_t* h) {
    bool out = false;
    if (!res || !IsArray(res)) return out;
    Protect("OuterSlice", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || g_phase != Ready || g_dirty) return;
        auto it = g_byRes.find(res);
        if (it == g_byRes.end()) return;
        const Tex& t = g_tex[it->second];
        if (!t.oslice || (ID3D11Resource*)t.clone[Outer] != res) return;
        out = true;
        if (w) *w = t.osw;
        if (h) *h = t.osh;
    });
    return out;
}

int FocusSlice(ID3D11Resource* original, int eye, uint32_t* w, uint32_t* h, bool view) {
    int out = 0;
    if (!original) return out;
    Protect("FocusSlice", [&] {
        std::lock_guard lock(g_cm);
        if (g_failed || g_phase != Ready || g_dirty) return;
        auto it = g_byRes.find(original);
        if (it == g_byRes.end()) return;
        const Tex& t = g_tex[it->second];
        if (!view && FocusTwinSlotLocked(t) == 1) {  // B20 K5b: with DLSS SR the focus scene clone (its own array or none)
            if (!t.sslice) return;
            out = eye == 1 && t.twin[1] ? 2 : 1;
            const D3D11_TEXTURE2D_DESC d = DescOf(t.clone[FocusScene]);
            if (w) *w = d.Width;
            if (h) *h = d.Height;
            return;
        }
        if (!t.slice || !t.clone[Focus]) return;
        out = eye == 1 && t.twin[0] ? t.twinSlice : t.slice;
        if (w) *w = t.sw;
        if (h) *h = t.sh;
    });
    return out;
}

bool IsArray(ID3D11Resource* res) { return res && g_arrOn.load(std::memory_order_acquire) && IsArrayFast(res); }

uint32_t Generation() { return g_cloneGen.load(std::memory_order_relaxed); }
uint32_t RightGeneration() { return g_rightGen.load(std::memory_order_relaxed); }

bool EngineSizes(float rt[4][2], int post[2]) {
    uint8_t* dev = g_dev;
    if (!dev || !hooks::TryRead(dev + g_devRtSize, rt[0], 8) ||
        !hooks::TryRead(dev + g_devRtSize + g_devStride, rt[1], 8) ||
        !hooks::TryRead(dev + g_devRtSize + 2 * g_devStride, rt[2], 8) ||
        !hooks::TryRead(dev + g_devRtSize + 3 * g_devStride, rt[3], 8))
        return false;
    uint8_t* p = nullptr;
    post[0] = post[1] = 0;
    if (hooks::TryRead(dev + g_devPost, &p, 8) && p) hooks::TryRead(p + kPostSize, post, 8);
    return true;
}

bool IsReady(bool outerIn) {
    bool out = false;
    Protect("IsReady", [&] {
        std::lock_guard lock(g_cm);
        const bool outerSet = g_inGroup && g_kind == Outer && (g_cur == Outer || g_cur == OuterScene);
        out = !g_failed && g_phase == Ready && g_enabled && !g_dirty && (!g_swapped || (outerIn && outerSet));
    });
    return out;
}

void SetFocusIdentity(bool on) {
    Protect("SetFocusIdentity", [&] {
        std::lock_guard lock(g_cm);
        if (on == g_identityWanted) return;
        g_identityWanted = on;
        const bool was = g_set[Focus].wanted;
        UpdateWantedLocked();
        if (was != g_set[Focus].wanted) {
            DropClonesLocked();
            g_dirty = true;
        }
    });
}

void SetFocusOwn(bool on) {
    Protect("SetFocusOwn", [&] {
        std::lock_guard lock(g_cm);
        if (on == g_ownWanted) return;
        g_ownWanted = on;
        const bool was = g_set[Focus].wanted;
        UpdateWantedLocked();
        if (was != g_set[Focus].wanted) {
            DropClonesLocked();
            g_dirty = true;
        }
    });
}

bool IsClone(ID3D11Resource* res) {
    bool out = false;
    if (!res) return out;
    Protect("IsClone", [&] {
        std::lock_guard lock(g_cm);
        out = g_byClone.count(res) != 0;
    });
    return out;
}

bool SwappedIn(Set set) {
    bool out = false;
    Protect("SwappedIn", [&] {
        std::lock_guard lock(g_cm);
        out = g_swapped && g_inGroup && g_cur == set;
    });
    return out;
}

RawScope::RawScope() : prev_(t_internal) { t_internal = true; }
RawScope::~RawScope() { t_internal = prev_; }

int ListForShot(Set set, ID3D11Resource** out, char (*labels)[64], int max) {
    int n = 0;
    Protect("ListForShot", [&] {
        std::lock_guard lock(g_cm);
        std::vector<const Tex*> list;
        for (auto& [obj, t] : g_tex)
            // B12 step 5: a slice has no texture (B20 K5: outer's either)
            if (t.clone[set] && !(set == Focus && t.slice) && !(set == Outer && t.oslice) &&
                !(set == FocusScene && t.sslice))  // B20 K5b
                list.push_back(&t);
        std::sort(list.begin(), list.end(), [](const Tex* a, const Tex* b) {
            if (a->desc.Width != b->desc.Width) return a->desc.Width > b->desc.Width;
            if (a->desc.Format != b->desc.Format) return a->desc.Format < b->desc.Format;
            return a->obj < b->obj;
        });
        for (const Tex* t : list) {
            if (n >= max) break;
            const D3D11_TEXTURE2D_DESC d = DescOf(t->clone[set]);
            const bool r = t->read[set], w = t->written[set];
            out[n] = t->clone[set];
            snprintf(labels[n], 64, "%s_%02d_%ux%u_f%d%s_%s", kSetNames[set], n, d.Width, d.Height, (int)d.Format,
                     d.SampleDesc.Count > 1 ? "ms" : "", r && w ? "rw" : w ? "w" : "r");
            Log("Clones: shot %s = clone of %s (object %p, original %p %u x %u)", labels[n], TexName(*t), (void*)t->obj,
                (void*)t->res, t->desc.Width, t->desc.Height);
            ++n;
        }
    });
    return n;
}

std::string Describe() {
    char buf[700] = "clones: (error)";
    Protect("Describe", [&] {
        std::lock_guard lock(g_cm);
        int clones[kSets] = {};
        double mb[kSets] = {};
        for (auto& [obj, t] : g_tex)
            for (int s = 0; s < kSets; ++s)
                if (t.clone[s]) {
                    ++clones[s];
                    mb[s] += CloneMb(t, t.clone[s]);
                }
        int twins = 0;
        double twinMb = 0;
        for (auto& [obj, t] : g_tex)
            for (ID3D11Texture2D* tw : t.twin)
                if (tw) {
                    ++twins;
                    twinMb += CloneMb(t, tw);
                }
        char sets[kSets][128] = {};
        for (int s = 0; s < kSets; ++s) {
            const SetState& st = g_set[s];
            if (s >= OuterScene && !g_sr) continue;
            char tw[48] = "";
            if (s == Focus && twins) snprintf(tw, sizeof(tw), ", focus R's own %d %.0f MB", twins, twinMb);
            if (!st.wanted)
                snprintf(sets[s], sizeof(sets[s]), "; %s at the %s size", kSetNames[s], s >= OuterScene ? "view" : "game");
            else
                snprintf(sets[s], sizeof(sets[s]), "; %s %u x %u: %d clones %.0f MB%s%s", kSetNames[s], st.w, st.h,
                         clones[s], mb[s], tw, st.failed ? " (FAILED)" : "");
        }
        char arrs[160] = "";
        if (!g_arrs.empty()) {
            double amb = 0;
            for (const ArrRec& a : g_arrs) amb += a.mb;
            snprintf(arrs, sizeof(arrs), "; two-slice arrays in place of %zu engine textures %.0f MB", g_arrs.size(), amb);
        }
        if (!g_rights.empty()) {
            double rmb = 0;
            for (const auto& [base, r] : g_rights)
                if (!r.slice) rmb += Megabytes(DescOf(r.tex));
            const size_t n = strlen(arrs);
            snprintf(arrs + n, sizeof(arrs) - n, "; outer R's own copies %zu, %.0f MB", g_rights.size(), rmb);
        }
        snprintf(buf, sizeof(buf), "clones %s (%s; %zu textures, %zu render targets listed%s%s%s%s%s)",
                 g_enabled ? "on" : "off", kPhaseNames[g_phase], g_tex.size(), g_rt.size(), sets[0], sets[1], sets[2],
                 sets[3], arrs);
    });
    return buf;
}

void OnPsConstantBuffers(ID3D11DeviceContext* c, UINT start, UINT num) {
    if (t_msDimsSet || !g_msDimsIn.load(std::memory_order_relaxed) || c != g_imm) return;
    if (start > mvrps::kMsDimsSlot || start + num <= mvrps::kMsDimsSlot || !g_msDimsCb) return;
    t_msDimsSet = true;
    c->PSSetConstantBuffers(mvrps::kMsDimsSlot, 1, &g_msDimsCb);
    t_msDimsSet = false;
    g_msDimsRebinds.fetch_add(1, std::memory_order_relaxed);
}

void SetMsDims(bool on) {
    g_msDimsOn = on;
    Log("Clones: multisampled texture size for outer's pixel shaders %s", on ? "on" : "off");
}
bool GetMsDims() { return g_msDimsOn.load(std::memory_order_relaxed); }

void LogStats(bool totals) {
    Protect("LogStats", [&] {
        std::lock_guard lock(g_cm);
        {
            static uint64_t s_bindsTot = 0, s_rebindsTot = 0;
            const uint64_t binds = g_msDimsBinds.exchange(0), rebinds = g_msDimsRebinds.exchange(0);
            s_bindsTot += binds;
            s_rebindsTot += rebinds;
            if (binds || rebinds || (totals && s_bindsTot))
                Log("Clones%s: multisampled texture size for outer's pixel shaders bound in %llu outer groups, bound "
                    "again after a game bind over its slot %llu times",
                    totals ? " (session total)" : "", (unsigned long long)(totals ? s_bindsTot : binds),
                    (unsigned long long)(totals ? s_rebindsTot : rebinds));
        }
        if (g_sr) {
            g_sceneEndsTot += g_sceneEnds;
            g_postVpFixedTot += g_postVpFixed;
            auto sw = [&](Set x) { return (unsigned long long)(totals ? g_ctot.swaps[x] + g_c.swaps[x] : g_c.swaps[x]); };
            Log("Clones%s: SR: scene phases ended at the TAA resolve %llu (swaps: outer scene %llu, focus scene %llu, "
                "outer %llu, focus %llu), viewports after it set to the view size %llu",
                totals ? " (session total)" : "", (unsigned long long)(totals ? g_sceneEndsTot : g_sceneEnds),
                sw(OuterScene), sw(FocusScene), sw(Outer), sw(Focus),
                (unsigned long long)(totals ? g_postVpFixedTot : g_postVpFixed));
            g_sceneEnds = 0;
            g_postVpFixed = 0;
        }
        for (int s = 0; s < kSets; ++s) g_ctot.swaps[s] += g_c.swaps[s];
        g_ctot.translated += g_c.translated;
        g_ctot.lateRestores += g_c.lateRestores;
        g_ctot.changed += g_c.changed;
        g_ctot.lists += g_c.lists;
        g_ctot.vpMismatch += g_c.vpMismatch;
        g_ctot.vpFixed += g_c.vpFixed;
        g_ctot.vpOutside += g_c.vpOutside;
        g_ctot.devSizes += g_c.devSizes;
        g_ctot.postSizes += g_c.postSizes;
        g_ctot.fixFwd += g_c.fixFwd;
        g_ctot.fixBack += g_c.fixBack;
        g_ctot.afterReads += g_c.afterReads;
        g_ctot.lazy += g_c.lazy;
        g_ctot.sizeMismatch += g_c.sizeMismatch;
        g_ctot.twinSwaps += g_c.twinSwaps;
        g_ctot.arrFix += g_c.arrFix;
        g_ctot.arrLazy += g_c.arrLazy;
        g_ctot.learnSkipped += g_c.learnSkipped;
        g_ctot.relearns += g_c.relearns;
        const uint64_t copies = g_arrCopies.exchange(0);
        g_arrCopiesTot += copies;
        const Counters& c = totals ? g_ctot : g_c;
        if (!g_arrs.empty() || g_arrMade)
            Log("Clones B17%s: two-slice arrays in place of %zu engine textures (%llu made in this process); the "
                "engine's own views or textures reached (and sent to the arrays) %llu, views made on the arrays for "
                "them %llu; CopyResource with an array as slice 0 copies %llu",
                totals ? " (session total)" : "", g_arrs.size(), (unsigned long long)g_arrMade,
                (unsigned long long)c.arrFix, (unsigned long long)c.arrLazy,
                (unsigned long long)(totals ? g_arrCopiesTot.load() : copies));
        const uint64_t sliceRes = g_sliceRes, sliceResolves = g_sliceResolves, sliceCopies = g_sliceCopies;
        g_sliceResTot += sliceRes;
        g_sliceResolvesTot += sliceResolves;
        g_sliceCopiesTot += sliceCopies;
        g_sliceRes = 0;
        g_sliceResolves = 0;
        g_sliceCopies = 0;
        if (sliceRes || sliceResolves || sliceCopies ||
            (totals && (g_sliceResTot || g_sliceResolvesTot || g_sliceResolveFails || g_sliceCopiesTot)))
            Log("Clones B12 slices%s: groups took a slice clone's array as a resource %llu times; resolves of such "
                "arrays sent to the group's slice %llu (B20 K5; left to the driver without a texture of the slice's size "
                "%llu in this process), a focus group's copies sent to its slice %llu (B20 K5b; outer's copies of its "
                "slice 0 see the whole slice)",
                totals ? " (session total)" : "", (unsigned long long)(totals ? g_sliceResTot : sliceRes),
                (unsigned long long)(totals ? g_sliceResolvesTot : sliceResolves),
                (unsigned long long)g_sliceResolveFails,
                (unsigned long long)(totals ? g_sliceCopiesTot : sliceCopies));
        if (c.swaps[0] || c.swaps[1] || c.lists || c.changed)
            Log("Clones stats%s: %s, groups with clones outer %llu focus %llu (with focus R's twins %llu, %zu views and "
                "textures twinned), %llu with bound views translated, %llu "
                "late restores, %llu lists watched (%llu again after a missed target), %llu learning groups not "
                "counted (nothing written in the game's size), %llu changed fields, %llu device sizes and %llu "
                "postprocess sizes swapped; viewports for an original on its clone %llu (scaled %llu), larger than the "
                "original %llu; bind fix: originals to clones %llu (views made on clones %llu), clones to originals "
                "%llu, outer's images read outside the groups (the desktop mirror) %llu; target size mismatches in proof "
                "groups %llu",
                totals ? " (session total)" : "", kPhaseNames[g_phase], (unsigned long long)c.swaps[0],
                (unsigned long long)c.swaps[1], (unsigned long long)c.twinSwaps, g_twin.size(),
                (unsigned long long)c.translated, (unsigned long long)c.lateRestores,
                (unsigned long long)c.lists, (unsigned long long)c.relearns, (unsigned long long)c.learnSkipped,
                (unsigned long long)c.changed, (unsigned long long)c.devSizes,
                (unsigned long long)c.postSizes,
                (unsigned long long)c.vpMismatch, (unsigned long long)c.vpFixed, (unsigned long long)c.vpOutside,
                (unsigned long long)c.fixFwd, (unsigned long long)c.lazy, (unsigned long long)c.fixBack,
                (unsigned long long)c.afterReads, (unsigned long long)c.sizeMismatch);
        const uint64_t hits = g_sameHits.exchange(0), miss = g_sameMiss.exchange(0);
        auto since = [](const std::atomic<uint64_t>& c, uint64_t& last) {
            const uint64_t now = c.load(std::memory_order_relaxed);
            const uint64_t d = now - last;
            last = now;
            return d;
        };
        const uint64_t vh = since(g_viewHits, g_viewHitsLog), vm = since(g_viewMiss, g_viewMissLog);
        const uint64_t vc = since(g_viewChecked, g_viewCheckedLog), vx = since(g_viewMismatch, g_viewMismatchLog);
        g_sameHitsTot += hits + vh;
        g_sameMissTot += miss + vm;
        const uint64_t h = totals ? g_sameHitsTot : hits + vh, m = totals ? g_sameMissTot : miss + vm;
        const uint64_t ck = totals ? g_viewChecked.load() : vc, mx = totals ? g_viewMismatch.load() : vx;
        if (h || m) {
            char chk[96] = "";
            if (ck || mx)
                snprintf(chk, sizeof(chk), "; hits checked through the lock %llu, mismatches %llu",
                         (unsigned long long)ck, (unsigned long long)mx);
            Log("Clones map cache%s (O1, [debug] clones_map_cache %d): binds without the lock %llu, locked %llu (%.1f%% "
                "without)%s; views made %llu",
                totals ? " (session total)" : "", g_mapMode.load(), (unsigned long long)h, (unsigned long long)m,
                100.0 * h / (h + m), chk, (unsigned long long)g_viewsMade.load());
        }
        g_c = Counters{};
    });
}

void SetMapCache(int mode) {
    mode = std::clamp(mode, (int)kMapLocked, (int)kMapCheck);
    if (mode >= kMapViews && !g_devHooked && g_d3dHooked) mode = kMapGen;
    if (mode == g_mapMode.load()) return;
    g_mapMode = mode;
    UpdateFastBit();
    static const char* const kNames[] = {"every bind through the lock", "one generation for the maps and the state",
                                         "per view and state, across groups",
                                         "per view and state, each hit checked through the lock"};
    Log("Clones: map cache %d (%s)", mode, kNames[mode]);
}
int GetMapCache() { return g_mapMode.load(); }
uint64_t MapMismatches() { return g_viewMismatch.load(); }
uint64_t MapChecked() { return g_viewChecked.load(); }

void SetLiveTrackFull(bool on) {
    Protect("SetLiveTrackFull", [&] {
        std::lock_guard lock(g_cm);
        if (g_ltFull == on) return;
        Log("Clones: focus's live track map at %s (%llu viewports scaled to its game-size clones so far)",
            on ? "the game's size" : "its size", (unsigned long long)g_ltVpScaled);
        g_ltFull = on;
        g_ltFullPending = true;
    });
}
bool GetLiveTrackFull() { return g_ltFull; }
void LiveTrackTask(bool running) {
    Protect("LiveTrackTask", [&] {
        std::lock_guard lock(g_cm);
        g_inLt = running;
    });
}
uint32_t PsHighSlotsGen() { return g_psHighGen.load(std::memory_order_relaxed); }
void NewPsViewEpoch() { ++g_psEpoch; }
ID3D11ShaderResourceView* PsView(ID3D11DeviceContext* c, UINT slot) {
    if (slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) return nullptr;
    if (c == g_imm && g_psSlot[slot].epoch == g_psEpoch) return g_psSlot[slot].v;
    ID3D11ShaderResourceView* v = nullptr;
    c->PSGetShaderResources(slot, 1, &v);
    if (v) v->Release();  // the context keeps it bound
    ++g_psViewReads;
    hookprof::Count(hookprof::CPsGet);
    if (c == g_imm) g_psSlot[slot] = {v, g_psEpoch};
    return v;
}
uint64_t PsViewReads() { return g_psViewReads; }
void TestViewMade(void* v) { ViewMade(v); }
uint64_t TestViewsMade() { return g_viewsMade.load(); }
bool TestMapCache(uint64_t& hits, uint64_t& locked) {
    hits = g_sameHits.load() + g_viewHits.load();
    locked = g_sameMiss.load() + g_viewMiss.load();
    return g_watch.load();
}

void Shutdown() {
    Protect("Shutdown", [&] {
        std::lock_guard lock(g_cm);
        g_watch = false;
        g_inGroup = false;
        if (g_swapped) RestoreLocked(nullptr);
        RestoreArraysLocked();
        DropClonesLocked();
        ReleaseGraveLocked();
        g_tex.clear();
        g_rt.clear();
        g_byRes.clear();
        g_pending.clear();
        g_gameW = g_gameH = 0;
        for (SetState& s : g_set) s = SetState{};
        g_enabled = false;
        g_dirty = false;
        g_groupFull = false;
        g_learnSkipped[0] = g_learnSkipped[1] = 0;
        g_missed = 0;
        if (!g_failed) g_phase = Waiting;
        g_c = g_ctot = Counters{};
        g_resetLogs = 0;
        g_callers.clear();
        g_fixCallers.clear();
        g_afterLogged = false;
        g_outsideCallers.clear();
        g_mismatchCallers.clear();
        g_vpN = g_vpSetN = 0;
        g_bound = nullptr;
        g_eye = g_swapEye = 0;
        UpdateFastBit();
        g_twinLogs = 0;
        g_arrCallers.clear();
        g_arrLogs = 0;
    });
}

void TestRegister(bool renderTarget, void* obj) {
    std::lock_guard lock(g_cm);
    g_installed = true;
    g_pending[(uint8_t*)obj] = renderTarget;
}

void TestDestroy(bool renderTarget, void* obj) { NoteDestroyed(obj, renderTarget); }

void TestSetDevice(void* device) {
    std::lock_guard lock(g_cm);
    g_devRtSize = 0x9b18;
    g_devStride = 0xe60;
    g_devDirty = 0xe448;
    g_devPost = 0x17b0;
    g_dev = (uint8_t*)device;
}

TestState TestGet() {
    std::lock_guard lock(g_cm);
    TestState s;
    s.phase = (int)g_phase;
    s.textures = (int)g_tex.size();
    s.renderTargets = (int)g_rt.size();
    for (auto& [obj, t] : g_tex)
        for (int i = 0; i < kSets; ++i) s.clones[i] += t.clone[i] ? 1 : 0;
    for (const SetState& st : g_set) {
        s.entries += (int)st.entries.size();
        s.targets += (int)st.targets.size();
        s.cloneUses += st.cloneUses;
        s.leaks += st.leakReads + st.leakWrites;
    }
    s.swapped = g_swapped;
    s.translated = g_c.translated + g_ctot.translated;
    s.viewportsFixed = g_c.vpFixed + g_ctot.vpFixed;
    s.viewportMismatches = g_c.vpMismatch + g_ctot.vpMismatch;
    s.bindsToClone = g_c.fixFwd + g_ctot.fixFwd;
    s.bindsToOriginal = g_c.fixBack + g_ctot.fixBack;
    s.readsAfter = g_c.afterReads + g_ctot.afterReads;
    s.lazyViews = g_c.lazy + g_ctot.lazy;
    int twinTex = 0;  // twins with a texture of their own (in g_twin; a slice clone's twin has none, B12 step 5)
    for (auto& [obj, t] : g_tex) {
        for (int k = 0; k < 2; ++k) {
            ID3D11Texture2D* c = t.clone[k ? FocusScene : Focus];
            s.twins += t.twin[k] ? 1 : 0;
            twinTex += t.twin[k] && c && g_twin.count(c) ? 1 : 0;
        }
    }
    s.twinViews = (int)g_twin.size() - twinTex;
    s.arrays = (int)g_arrs.size();
    s.arrayFixes = g_c.arrFix + g_ctot.arrFix;
    s.arrayLazy = g_c.arrLazy + g_ctot.arrLazy;
    s.arrayCopies = g_arrCopies.load() + g_arrCopiesTot.load();
    s.sliceResolves = g_sliceResolves + g_sliceResolvesTot;
    s.sliceCopies = g_sliceCopies + g_sliceCopiesTot;
    s.sliceResolveFails = g_sliceResolveFails;
    s.learned[0] = g_set[Outer].learned;
    s.learned[1] = g_set[Focus].learned;
    s.learnSkipped = g_c.learnSkipped + g_ctot.learnSkipped;
    s.relearns = g_c.relearns + g_ctot.relearns;
    s.setFailed[0] = g_set[Outer].failed;
    s.setFailed[1] = g_set[Focus].failed;
    for (auto& [obj, t] : g_tex) s.sceneSlices += t.sslice && t.clone[FocusScene] ? 1 : 0;
    return s;
}

}  // namespace qvfr::clones
