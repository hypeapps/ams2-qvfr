#include "dlaa.h"

#include <d3d11_1.h>

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include "clones.h"
#include "common.h"
#include "context_hooks.h"
#include "diag.h"
#include "display_redraw.h"
#include "far_plane.h"
#include "framegen_source.h"
#include "fsr.h"
#include "gpu.h"
#include "hook_prof.h"
#include "hooks.h"
#include "jitter_seq.h"
#include "mvr_motion.h"
#include "mvr_pass.h"
#include "ngx_log.h"
#include "nr.h"
#include "quad.h"
#include "samplers.h"
#include "sr.h"
#include "sr_cb.h"
#include "sun_fx.h"

#ifdef QVFR_HAVE_DLSS
#include <nvsdk_ngx_helpers_d3d.h>

#include "dlaa_cockpit_cs.h"  // kDlaaCockpitCS (fxc from shaders/dlaa.hlsl)
#include "dlaa_displays_cs.h"  // kDlaaDisplaysCS
#include "dlaa_fsr_depth_cs.h"  // kDlaaFsrDepthCS
#include "dlaa_mask_cs.h"     // kDlaaMaskCS
#include "sr_color_ps.h"       // kSrColorPS (fxc from shaders/sr.hlsl)
#include "sr_depth_ps.h"       // kSrDepthPS
#include "sr_smooth_ps.h"      // kSrSmoothPS
#include "sr_vs.h"             // kSrVS
#endif

namespace qvfr::dlaa {

namespace {

using hooks::Id;
using hooks::Module;

// CTAAControl resolve and locks (vtable slots 8 and 7): this, source color, normal/stencil, render context, camera,
// an 8-byte argument, view slot. They record into the engine's command buffers; the D3D11 draw comes at replay.
using TaaFn = void(__fastcall*)(void* taa, void* src, void* normal, uint32_t ctx, void* camera, uint64_t a6, int view);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);

TaaFn o_resolve = nullptr;
TaaFn o_locks = nullptr;
DrawIndexedFn o_drawIndexed = nullptr;

constexpr uint32_t kMaxCtx = 16;
constexpr int kMaxEvalFails = 20;  // consecutive failed evaluations before the game's TAA takes over for the session
enum { kNotTaa, kDone, kFailed };  // what a DrawIndexed(6) turned out to be

bool g_installed = false;
bool g_capture = false;              // InstallCapture: the resolve and SetJitter hooks without DLAA
bool g_failed = false;               // a hard failure (NGX, faults): the game's TAA for the rest of the session
std::atomic<bool> g_on{false};       // hooks in place and not failed
std::atomic<bool> g_active{true};    // hotkey: DLAA (true) or the game's TAA
std::atomic<int> g_gameTaaReq{-1};   // sequence switch dlss_game_taa for the next frame start (-1 = none)
void** g_devGlobal = nullptr;        // address of the engine device pointer
std::atomic<bool> g_d3dHooked{false};  // D_Resolve may run on several recording threads
bool g_external = false;             // quad mode: the draws come from sun_fx's DrawIndexed hook (Replace)
// Quad eye group being replayed (-1 = none, stereo): its own DLSS feature. Index group + 1 in the per-view arrays.
std::atomic<int> g_group{-1};
constexpr int kViews = 5;
constexpr const char* kViewName[kViews] = {"eye", "outer L", "outer R", "focus L", "focus R"};
std::atomic<uint64_t> g_viewEvals[kViews];
uint64_t g_lastViewEvals[kViews] = {};
bool g_viewLogged[kViews] = {};  // first DLSS evaluation of the view logged
bool g_keyDown = false;
std::atomic<bool> g_sr{false};  // DLSS SR: [dlaa] mode=dlss (sr.h in stereo), in quad views also from TurnSrOn
// The upscaler is AMD FSR instead of DLSS ([dlaa] upscaler, chosen when the first TAA resolve starts the backend).
// Both may be ready at once: the [dlaa] key hotkey and the dlss_upscaler switch change it while the game runs.
bool g_fsr = false;
bool g_fsrReady = false;               // fsr::Start succeeded on this device
bool g_ngxTried = false;               // InitNgx ran on this device (it is not tried again)
std::atomic<int> g_upscalerReq{-1};    // 0 DLSS, 1 FSR at the next TAA resolve (-1 = none)
bool g_haveFsr = false, g_haveDlss = false;  // their DLLs are in x64\qvfr (Install)
unsigned g_vendor = 0;                 // PCI vendor id of the game's graphics card (InitBackend; 0 = not known yet)
int g_cfgUpscaler = -1;                // the [dlaa] upscaler applied last (OnFrameStart)
bool g_startFailed = false;            // g_failed because the upscaler did not start: the other one may (OnFrameStart)
const char* Upscaler() { return g_fsr ? "FSR" : "DLSS"; }
// Displays/cockpit from the game's TAA (ini, read live); not with DLSS SR (the game's TAA would run at the render size)
// and not with [dlaa] display_pass (the displays pass takes these pixels).
int CockpitTaaNow() { return g_sr || Cfg().dlaaDisplayPass ? 0 : Cfg().dlaaCockpitTaa; }
// DLSS's bias-current-color mask ([dlaa] bias_mask, diagnostic, shaders/dlaa.hlsl), 0 = none. DLSS 310.9 with preset K
// ignores it, even on the whole image (dlaa-plan S2.4 A, run 2).
float MaskValueNow() { return Cfg().dlaaBiasMask; }
// Stencil high byte bits of the mask and the displays pass (as CSCockpit's): 0x88 displays and mirrors, 0x80 the whole
// player's car.
uint32_t MaskBitsNow() { return Cfg().dlaaCockpitTaa >= 2 ? 0x80 : 0x88; }
const char* MaskBitsText(uint32_t bits) {
    return bits == 0x80 ? "displays, mirrors and the player's car" : "displays and mirrors";
}
// Displays pass (cockpit_taa > 0 instead of the game's TAA; with DLSS SR always, else with [dlaa] display_pass;
// shaders/dlaa.hlsl CSDisplays): after DLSS the displays and mirrors take the current frame alone (DLSS leaves trails
// of changing digits there).
bool DisplaysNow() { return Cfg().dlaaCockpitTaa > 0 && (g_sr || Cfg().dlaaDisplayPass); }
// Quad views: outer's displays stay with DLSS unless [dlaa] outer_display_pass. The gaze puts the focus on what the
// player reads, and the current frame alone flickers in the periphery (more so at outer's lower density).
// `scale`: render size over output size. Below [dlaa] display_pass_min_scale the current frame alone has too few pixels
// per digit stroke and flickers with the jitter, so DLSS keeps the displays (the margin covers the rounded render size).
bool DisplaysFor(int view, double scale) {
    return DisplaysNow() && (view == 0 || view >= 3 || Cfg().dlaaOuterDisplayPass) &&
           scale + 0.005 >= Cfg().dlaaDisplayPassMinScale;
}
const char* CockpitText(int mode) {
    return mode == 0 ? "nothing" : mode == 1 ? "displays and mirrors" : "displays, mirrors and the player's car";
}
thread_local bool t_after = false;  // the forwarded draw is the game's TAA resolve: DLSS and the cockpit after it
// Benchmark sequence switches: the preset of all views, of outer's, of focus's; -1 = not set.
std::atomic<int> g_presetSwitch[3] = {-1, -1, -1};
// The preset of a view (kViewName): a benchmark switch, else the ini's for that kind of view.
int PresetFor(int view) {
    const int kind = view == 0 ? g_presetSwitch[0].load() : g_presetSwitch[view <= 2 ? 1 : 2].load();
    if (kind >= 0) return kind;
    if (g_presetSwitch[0].load() >= 0) return g_presetSwitch[0].load();
    const Config& c = Cfg();
    return view == 0 ? c.dlaaPreset : view <= 2 ? c.dlaaOuterPreset : c.dlaaFocusPreset;
}
std::string PresetName(int p) {
    char buf[16];
    snprintf(buf, sizeof(buf), p > 0 ? "%c" : "default", 'a' + p - 1);
    return buf;
}
std::string ExposureText() {
    char buf[128];
    const int outer = PresetFor(1), focus = PresetFor(3);
    const std::string names = Cfg().quadMode == QuadMode::Off ? PresetName(PresetFor(0))
                              : outer == focus               ? PresetName(outer)
                                                             : "outer " + PresetName(outer) + ", focus " + PresetName(focus);
    snprintf(buf, sizeof(buf), "exposure auto x %g, preset %s", Cfg().dlaaExposureScale, names.c_str());
    return buf;
}
std::atomic<uint64_t> g_frame{0};
std::atomic<uint64_t> g_lastOkFrame{0};  // frame of the last DLSS evaluation (locks may be skipped)
// A view's DLSS feature that a newer one of the same view replaced (another size: a transition frame, a changed
// render scale) is released once it has not run for this many frames.
constexpr uint64_t kFeatureIdleFrames = 300;
std::atomic<uint32_t> g_lastCtx{0};      // render context of the last recorded TAA resolve (jitter index)
int g_diagLogs = 0;

// SetJitter (device vtable +0x940): the last non-zero offset and the frame counter it was set at (render thread).
using SetJitterFn = void(__fastcall*)(void* dev, const float* offset, uint32_t ctx);
SetJitterFn o_setJitter = nullptr;
constexpr size_t kFrameCounterOffset = 0x1dcc;  // engine device: frame counter (device vtable +0x930)
float g_jit[2] = {0, 0};
uint32_t g_jitCounter = 0xFFFFFFFFu;
uint32_t g_jitCtx = 0;
uint64_t g_setCalls = 0, g_setNonzero = 0, g_lastSetCalls = 0, g_lastSetNonzero = 0;
int g_setLogs = 0;
std::atomic<int> g_traceLeft{0};  // TraceJitter: further SetJitter calls to log

// GetJitter (device vtable +0x2f8, jitter_seq.h): the engine asks it for the frame's projection offset in the 4 render
// tasks before SetJitter, and for the frame before in COMMON_BUFFER2 (cameraJitter.zw). While DLSS replaces the game's
// TAA the offset may come from another sequence ([dlaa] jitter). The mode and phase count are latched per engine frame
// counter, so every view and both constant buffer fields of one frame agree even if the mode changes in between.
using GetJitterFn = float*(__fastcall*)(void* dev, float* out, uint32_t frame);
GetJitterFn o_getJitter = nullptr;
std::atomic<int> g_jitterSwitch{-1};  // benchmark sequence switch dlss_jitter, -1 = the ini's
constexpr uint32_t kLatchValid = 1u << 31;
// Low 32 bits of a latch: mode (bits 0-7), phases (8-23), kLatchValid; high 32 bits: the engine frame counter.
std::atomic<uint32_t> g_jitterNow{0};  // render thread at frame start: what new frames take
std::atomic<uint64_t> g_jitterLatch{0}, g_jitterPrevLatch{0};
std::atomic<uint64_t> g_jitterReplaced{0};
uint64_t g_lastJitterReplaced = 0;
uint32_t g_jitterLogged = ~0u;  // render thread: g_jitterNow last logged
bool g_getJitterHooked = false;

bool g_faultLogged = false;
thread_local bool t_inside = false;  // inside our evaluation

std::atomic<uint64_t> g_evals{0}, g_fallbacks{0}, g_locksSkipped{0}, g_resolves{0};
std::atomic<uint64_t> g_srEvals{0};  // DLSS SR evaluations (render size -> eye size)
uint64_t g_lastSrEvals = 0;
uint64_t g_lastEvals = 0, g_lastFallbacks = 0, g_lastLocks = 0, g_lastResolves = 0;
// Time from the quad views' first builder call (the track loads) without a TAA resolve after which the game's TAA
// counts as off. The first resolve comes 10 to 25 s after that call (the rest of the loading). Render thread.
constexpr double kNoTaaMs = 90000;
double g_trackStartMs = -1;
bool g_taaChecked = false;
std::mutex g_sm;
std::string g_state = "not started";

void SetState(const std::string& s) {
    std::lock_guard lock(g_sm);
    g_state = s;
    diag::Set("DLAA", s);
}

// The state while DLSS runs; with DLSS SR it names the render scales in use.
bool g_ran = false, g_ranQuad = false;
float g_scaleNow[2] = {-1, -1};  // focus (stereo: the eye) and outer after a live change; -1: the ini's at the start
void SetRunningState(bool quad) {
    g_ran = true;
    g_ranQuad = quad;
    char state[128];
    const Config& cfg = Cfg();
    const float focus = g_scaleNow[0] >= 0 ? g_scaleNow[0] : quad ? cfg.dlaaFocusRenderScale : cfg.dlaaRenderScale;
    const float outer = g_scaleNow[1] >= 0 ? g_scaleNow[1] : cfg.dlaaOuterRenderScale;
    const char* sr = g_fsr ? "FSR upscaling" : "DLSS Super Resolution";
    if (!g_sr)
        snprintf(state, sizeof(state), "%s (%s replaces the game's TAA)", quad ? "on in quad views" : "on", Upscaler());
    else if (quad)
        snprintf(state, sizeof(state), "on in quad views (%s: focus %.0f%%, peripheral %.0f%%)", sr, focus * 100,
                 outer * 100);
    else
        snprintf(state, sizeof(state), "on (%s: %.0f%%)", sr, focus * 100);
    SetState(state);
}

template <class F>
bool Protect(const char* where, F&& f) {
    unsigned long code = 0;
    __try {
        f();
        return true;
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        if (!g_faultLogged) {
            g_faultLogged = true;
            Log("ERROR: exception 0x%08lX in DLAA (%s); the game's TAA for the rest of the session", code, where);
        }
        g_failed = true;
        g_on = false;
        return false;
    }
}

// At VR_Shutdown: one step each, so a fault in one (the drivers' NGX) leaves the others to run.
template <class F>
void ProtectShutdown(const char* step, F&& f) {
    unsigned long code = 0;
    __try {
        f();
    } __except (code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Log("ERROR: exception 0x%08lX in DLAA at shutdown (%s); the other steps go on", code, step);
    }
}

bool Pressed(int mod, int key, bool& wasDown) {
    bool down = key && (GetAsyncKeyState(key) & 0x8000) && (!mod || (GetAsyncKeyState(mod) & 0x8000));
    bool pressed = down && !wasDown;
    wasDown = down;
    return pressed;
}

template <class T>
void SafeRelease(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

bool IsTypeless(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return true;
        default:
            return false;
    }
}

#ifdef QVFR_HAVE_DLSS

// ---------------------------------------------------------------- NGX and DLSS

constexpr const char* kProjectId = "6f1d3a8e-2c4b-4e7a-9b15-a2e5c9f40001";  // NGX project id (GUID form, ours)

struct Feature {
    NVSDK_NGX_Handle* handle = nullptr;
    // FSR instead (g_fsr): its view of shared textures and our UAV on its depth.
    bool fsrBackend = false;  // made for FSR (g_fsr at its creation)
    fsr::View* fsr = nullptr;
    ID3D11UnorderedAccessView* fsrDepthUav = nullptr;
    int64_t fsrLastQpc = 0;  // the last evaluation's time (FSR's frame time)
    int view = 0;       // index in kViewName (quad eye group + 1)
    uintptr_t key = 0;  // the motion vector texture
    UINT w = 0, h = 0;    // render size (DLSS input)
    UINT ow = 0, oh = 0;  // output size (DLAA: the render size; DLSS SR: the eye size)
    int flags = 0;
    int preset = -1;
    uint64_t lastFrame = 0;
    bool fresh = true;
};

struct Scratch {
    ID3D11Texture2D* tex = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;  // made on first use (UavFor)
    ID3D11ShaderResourceView* srv = nullptr;   // made on first use (SrvFor)
    UINT w = 0, h = 0, mips = 0, arr = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    UINT bind = 0;
    uint64_t used = 0;  // g_evalSeq of the evaluation that last asked for it
};

ID3D11Device* g_dev = nullptr;  // referenced; NGX lives on this device
ID3D11DeviceContext1* g_ctx1 = nullptr;
ID3DDeviceContextState* g_ctxState = nullptr;
uint32_t g_gen = 0;
bool g_ngxInit = false;
NVSDK_NGX_Parameter* g_params = nullptr;
std::vector<Feature> g_feat;
std::atomic<size_t> g_featCount{0};  // g_feat.size() for the stats line (another thread)
std::vector<Scratch> g_scratch;
uint64_t g_evalSeq = 0;  // advanced at each Evaluate: scratch textures it asked for are not evicted during it
int g_evalFails = 0;
int g_sizeLogs = 0;
std::atomic<int> g_ngxLogLines{0};
std::atomic<int> g_ngxPresetLines{0};
// While FeatureFor creates a feature: NGX's tag of its quality mode and the view (the preset line to keep).
std::atomic<const char*> g_ngxMode{nullptr};
std::atomic<int> g_ngxView{-1};
bool g_formatsLogged[kViews] = {};
// Bias-current-color mask (shaders/dlaa.hlsl, [dlaa] bias_mask).
ID3D11ComputeShader* g_maskCs = nullptr;
ID3D11ComputeShader* g_cockpitCs = nullptr;
ID3D11Buffer* g_cockpitCb = nullptr;
uint32_t g_cockpitCbBits = 0;
uint64_t g_cockpitEvals = 0;
ID3D11Buffer* g_maskCb = nullptr;
float g_maskCbValue = -1;
uint32_t g_maskCbBits = 0;
bool g_maskFailed = false;
bool g_maskSizeLogged = false;
bool g_maskViewLogged[kViews] = {};
// Displays pass (DisplaysNow): shader, constants (dispBits, jitter, scale, render size), evaluations.
ID3D11ComputeShader* g_dispCs = nullptr;
ID3D11Buffer* g_dispCb = nullptr;
bool g_dispFailed = false;
uint64_t g_dispEvals = 0;
// The mask's and the displays pass's own view of the game's normal/stencil: one slice as a one-slice array (the game's
// view may be a slice of an array: focus's scene clones with MVR, B20 K5b). Holds the texture; the oldest goes past 8.
struct StencilView {
    ID3D11Resource* res = nullptr;
    UINT slice = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    ID3D11ShaderResourceView* srv = nullptr;
};
std::vector<StencilView> g_stencilViews;
uint64_t g_maskEvals = 0;

// FSR's depth conversion (shaders/dlaa.hlsl CSFsrDepth) and its constants; FSR evaluations, failures logged.
ID3D11ComputeShader* g_fsrDepthCs = nullptr;
ID3D11Buffer* g_fsrDepthCb = nullptr;
struct FsrDepthParams {
    float nearM, farM;
    uint32_t gameFar;
    float pad;
};
static_assert(sizeof(FsrDepthParams) == 16, "FsrDepthParams in shaders/dlaa.hlsl");
FsrDepthParams g_fsrDepthNow{};  // in g_fsrDepthCb; nearM 0: nothing yet
uint64_t g_fsrEvals = 0;
int g_fsrFailLogs = 0;

// A view's upscaler released: NGX's feature now, FSR's view once both devices are through it (fsr.h Release).
void ReleaseFeature(Feature& f) {
    if (f.handle) NVSDK_NGX_D3D11_ReleaseFeature(f.handle);
    f.handle = nullptr;
    if (f.fsr) {
        IUnknown* keep[] = {f.fsrDepthUav};
        fsr::Release(g_ctx1, f.fsr, keep, f.fsrDepthUav ? 1 : 0);
    }
    f.fsr = nullptr;
    SafeRelease(f.fsrDepthUav);
}

void NVSDK_CONV NgxLog(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    if (!message) return;
    std::string s(message);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    const char* mode = g_ngxMode.load();
    switch (ngxlog::Classify(s, mode)) {
        case ngxlog::Kind::Drop: return;
        case ngxlog::Kind::Preset: {
            if (g_ngxPresetLines.fetch_add(1) >= 100) return;
            const int view = g_ngxView.load();
            Log("NGX preset (%s %s): %s", view >= 0 && view < kViews ? kViewName[view] : "?", mode, s.c_str());
            return;
        }
        default:
            if (g_ngxLogLines.fetch_add(1) >= 200) return;
            Log("NGX: %s", s.c_str());
    }
}

void DropCarry();  // DLSS SR (below)

std::string ResultText(NVSDK_NGX_Result r) {
    char buf[64];
    snprintf(buf, sizeof(buf), "0x%08X", (unsigned)r);
    const wchar_t* w = GetNGXResultAsString(r);
    return w ? Narrow(w) + " (" + buf + ")" : std::string(buf);
}

void DropNgxLocked() {
    for (Feature& f : g_feat) ReleaseFeature(f);
    g_feat.clear();
    if (g_fsrReady) fsr::Shutdown(g_ctx1);
    SafeRelease(g_fsrDepthCs);
    SafeRelease(g_fsrDepthCb);
    g_fsrDepthNow = {};
    g_featCount = 0;
    for (Scratch& s : g_scratch) {
        SafeRelease(s.srv);
        SafeRelease(s.uav);
        SafeRelease(s.tex);
    }
    g_scratch.clear();
    mvrmotion::Release();
    SafeRelease(g_cockpitCs);
    SafeRelease(g_cockpitCb);
    g_cockpitCbBits = 0;
    SafeRelease(g_maskCs);
    SafeRelease(g_maskCb);
    g_maskCbValue = -1;
    g_maskFailed = false;
    for (StencilView& v : g_stencilViews) SafeRelease(v.srv);
    g_stencilViews.clear();
    SafeRelease(g_dispCs);
    SafeRelease(g_dispCb);
    g_dispFailed = false;
    DropCarry();
    if (g_params) NVSDK_NGX_D3D11_DestroyParameters(g_params);
    g_params = nullptr;
    if (g_ngxInit && g_dev) NVSDK_NGX_D3D11_Shutdown1(g_dev);
    g_ngxInit = false;
    g_ngxTried = false;
    g_fsr = g_fsrReady = false;
    SafeRelease(g_ctxState);
    SafeRelease(g_ctx1);
    SafeRelease(g_dev);
}

// The game's device and our own context state for the upscaler's work (either backend).
bool InitDevice(ID3D11DeviceContext* c) {
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    if (!dev) return false;
    g_dev = dev;
    g_gen = gpu::Generation();
    if (FAILED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&g_ctx1)) || !g_ctx1) {
        Log("DLAA: no ID3D11DeviceContext1; the game's TAA stays");
        SetState("off: no ID3D11DeviceContext1");
        return false;
    }
    ID3D11Device1* dev1 = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1)) || !dev1) {
        Log("DLAA: no ID3D11Device1; the game's TAA stays");
        SetState("off: no ID3D11Device1");
        return false;
    }
    D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
    HRESULT hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                                &g_ctxState);
    dev1->Release();
    if (FAILED(hr) || !g_ctxState) {
        Log("DLAA: CreateDeviceContextState failed (0x%08lX); the game's TAA stays", (unsigned long)hr);
        SetState("off: CreateDeviceContextState failed");
        return false;
    }
    return true;
}

bool InitNgx() {
    ID3D11Device* dev = g_dev;
    g_ngxTried = true;
    const std::wstring dllDir = RuntimeDir().wstring();
    const wchar_t* paths[] = {dllDir.c_str()};
    NVSDK_NGX_FeatureCommonInfo fi{};
    fi.PathListInfo.Path = paths;
    fi.PathListInfo.Length = 1;
    fi.LoggingInfo.LoggingCallback = NgxLog;
    fi.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
    fi.LoggingInfo.DisableOtherLoggingSinks = true;
    const std::wstring data = LogDir().wstring();
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "0.1",
                                                             data.c_str(), dev, &fi, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) {
        Log("DLAA: NGX init failed: %s; the game's TAA stays", ResultText(r).c_str());
        SetState("off: NVIDIA NGX init failed (" + ResultText(r) + ")");
        return false;
    }
    g_ngxInit = true;
    NVSDK_NGX_Parameter* caps = nullptr;
    r = NVSDK_NGX_D3D11_GetCapabilityParameters(&caps);
    int avail = 0, needsDriver = 0, initResult = 0;
    if (NVSDK_NGX_SUCCEED(r) && caps) {
        NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
        NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
        NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &initResult);
        NVSDK_NGX_D3D11_DestroyParameters(caps);
    }
    Log("DLAA: NGX ready on device %p; DLSS available %d, needs a newer driver %d, init result 0x%08X", (void*)dev,
        avail, needsDriver, (unsigned)initResult);
    if (!avail) {
        SetState(needsDriver ? "off: DLSS needs a newer NVIDIA driver" : "off: DLSS not available on this GPU");
        return false;
    }
    r = NVSDK_NGX_D3D11_AllocateParameters(&g_params);
    if (NVSDK_NGX_FAILED(r) || !g_params) {
        Log("DLAA: NGX parameters failed: %s; the game's TAA stays", ResultText(r).c_str());
        SetState("off: NVIDIA NGX parameters failed (" + ResultText(r) + ")");
        return false;
    }
    SetState("on (DLSS ready)");
    return true;
}

bool InitFsr() {
    std::string why;
    const fsr::Provider p = Cfg().dlaaFsrVersion == 3 ? fsr::Provider::Fsr3 : fsr::Provider::Newest;
    if (!fsr::Start(g_dev, RuntimeDir().wstring(), p, why)) {
        Log("DLAA: AMD FSR could not start: %s", why.c_str());
        SetState("off: AMD FSR could not start (" + why + ")");
        return false;
    }
    g_fsrReady = true;
    SetState("on (FSR ready: " + fsr::Providers() + ")");
    return true;
}

// NGX's objects of a failed start let go of (DLSS is not tried again on this device).
void DropNgxOnly() {
    if (g_params) NVSDK_NGX_D3D11_DestroyParameters(g_params);
    g_params = nullptr;
    if (g_ngxInit) NVSDK_NGX_D3D11_Shutdown1(g_dev);
    g_ngxInit = false;
}

// The device, then the upscaler the panel or the sequence switch asked for, else [dlaa] upscaler's.
bool InitBackend(ID3D11DeviceContext* c) {
    if (!InitDevice(c)) return false;
    const int asked = g_upscalerReq.exchange(-1);
    g_cfgUpscaler = Cfg().dlaaUpscaler;
    g_vendor = fsr::AdapterVendor(g_dev);
    const bool fsrWanted = (asked >= 0 ? asked : g_cfgUpscaler) == 1;
    Log("DLAA: upscaler %s, GPU vendor 0x%04X", fsrWanted ? "fsr" : "dlss", g_vendor);
    if (fsrWanted) return g_fsr = InitFsr();
    return InitNgx();
}

void ResetAllLocked();

// The hotkey's or the sequence switch's upscaler (render thread, at a TAA resolve): started on first use, the
// histories begin again. False: it is not available here, the current one stays.
bool SwitchUpscaler(bool toFsr) {
    bool ok = toFsr ? g_fsrReady || InitFsr() : g_params != nullptr;
    if (!toFsr && !ok && !g_ngxTried) {
        ok = InitNgx();
        if (!ok) DropNgxOnly();
    }
    if (!ok) {
        Log("DLAA: %s is not available; the upscaler stays %s", toFsr ? "FSR" : "DLSS", Upscaler());
        if (g_ran) SetRunningState(g_ranQuad);
        return false;
    }
    g_fsr = toFsr;
    ResetAllLocked();
    for (bool& logged : g_viewLogged) logged = false;  // the next evaluations log the upscaler and set the state
    Log("DLAA: the upscaler is now %s%s%s", Upscaler(), toFsr ? " " : "", toFsr ? fsr::ProviderInUse().c_str() : "");
    return true;
}

bool EnsureFsrDepthShader() {
    if (g_fsrDepthCs && g_fsrDepthCb) return true;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_dev->CreateComputeShader(kDlaaFsrDepthCS, sizeof(kDlaaFsrDepthCS), nullptr, &g_fsrDepthCs)) ||
        FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_fsrDepthCb))) {
        SafeRelease(g_fsrDepthCs);
        SafeRelease(g_fsrDepthCb);
        return false;
    }
    g_fsrDepthNow = {};
    return true;
}

// A single texture we own that matches `like` (size, mips) in format `fmt` with the given bind flags. Always one slice:
// DLSS takes 2D textures, and an engine target may be a two-slice array (MVR B17, clones.h), whose CopyResource into
// it copies slice 0.
ID3D11Texture2D* ScratchFor(const D3D11_TEXTURE2D_DESC& like, DXGI_FORMAT fmt, UINT bind) {
    for (Scratch& s : g_scratch)
        if (s.tex && s.w == like.Width && s.h == like.Height && s.mips == like.MipLevels && s.arr == 1 &&
            s.fmt == fmt && s.bind == bind) {
            s.used = g_evalSeq;
            return s.tex;
        }
    // A DLSS SR session with the mask holds about 11: 4 at the eye size from the learning frames, 3-4 per view size.
    // Past the cap the least recently used goes, never one this evaluation already holds.
    if (g_scratch.size() >= 16) {
        auto lru = g_scratch.end();
        for (auto it = g_scratch.begin(); it != g_scratch.end(); ++it)
            if (it->used != g_evalSeq && (lru == g_scratch.end() || it->used < lru->used)) lru = it;
        if (lru != g_scratch.end()) {
            SafeRelease(lru->srv);
            SafeRelease(lru->uav);
            SafeRelease(lru->tex);
            g_scratch.erase(lru);
        }
    }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = like.Width;
    d.Height = like.Height;
    d.MipLevels = like.MipLevels;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = bind;
    Scratch s{};
    HRESULT hr = g_dev->CreateTexture2D(&d, nullptr, &s.tex);
    if (FAILED(hr) || !s.tex) {
        Log("DLAA: texture %ux%u format %d bind 0x%X failed (0x%08lX)", d.Width, d.Height, (int)fmt, bind,
            (unsigned long)hr);
        return nullptr;
    }
    s.w = d.Width;
    s.h = d.Height;
    s.mips = d.MipLevels;
    s.arr = d.ArraySize;
    s.fmt = fmt;
    s.bind = bind;
    s.used = g_evalSeq;
    g_scratch.push_back(s);
    Log("DLAA: texture %ux%u format %d bind 0x%X created", d.Width, d.Height, (int)fmt, bind);
    return s.tex;
}

ID3D11UnorderedAccessView* UavFor(ID3D11Texture2D* tex) {
    for (Scratch& s : g_scratch) {
        if (s.tex != tex) continue;
        if (!s.uav && FAILED(g_dev->CreateUnorderedAccessView(tex, nullptr, &s.uav))) {
            Log("DLAA: UAV for texture %ux%u format %d failed", s.w, s.h, (int)s.fmt);
            s.uav = nullptr;
        }
        return s.uav;
    }
    return nullptr;
}

ID3D11ShaderResourceView* SrvFor(ID3D11Texture2D* tex) {
    for (Scratch& s : g_scratch) {
        if (s.tex != tex) continue;
        if (!s.srv && FAILED(g_dev->CreateShaderResourceView(tex, nullptr, &s.srv))) {
            Log("DLAA: SRV for texture %ux%u format %d failed", s.w, s.h, (int)s.fmt);
            s.srv = nullptr;
        }
        return s.srv;
    }
    return nullptr;
}

// Our one-slice array view of `slice` of the game's normal/stencil in format `fmt` (StencilView).
ID3D11ShaderResourceView* StencilViewFor(ID3D11Resource* res, UINT slice, DXGI_FORMAT fmt) {
    for (size_t i = 0; i < g_stencilViews.size(); ++i) {
        StencilView& v = g_stencilViews[i];
        if (v.res != res || v.slice != slice || v.fmt != fmt) continue;
        if (i + 1 != g_stencilViews.size()) std::rotate(g_stencilViews.begin() + i, g_stencilViews.begin() + i + 1,
                                                        g_stencilViews.end());  // most recent last
        return g_stencilViews.back().srv;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    d.Texture2DArray.MostDetailedMip = 0;
    d.Texture2DArray.MipLevels = 1;
    d.Texture2DArray.FirstArraySlice = slice;
    d.Texture2DArray.ArraySize = 1;
    StencilView v{res, slice, fmt, nullptr};
    if (FAILED(g_dev->CreateShaderResourceView(res, &d, &v.srv)) || !v.srv) {
        v.srv = nullptr;  // kept as a failed entry: not tried (and logged) again each frame
        Log("DLAA: view of the stencil (slice %u, format %d) failed; no bias mask there", slice, (int)fmt);
    }
    if (g_stencilViews.size() >= 8) {
        SafeRelease(g_stencilViews.front().srv);
        g_stencilViews.erase(g_stencilViews.begin());
    }
    g_stencilViews.push_back(v);
    return v.srv;
}

bool EnsureCockpitShader() {
    if (g_cockpitCs && g_cockpitCb) return true;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_dev->CreateComputeShader(kDlaaCockpitCS, sizeof(kDlaaCockpitCS), nullptr, &g_cockpitCs)) ||
        FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_cockpitCb))) {
        SafeRelease(g_cockpitCs);
        SafeRelease(g_cockpitCb);
        return false;
    }
    g_cockpitCbBits = 0;
    return true;
}

bool EnsureDisplaysShader() {
    if (g_dispCs && g_dispCb) return true;
    if (g_dispFailed) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 48;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_dev->CreateComputeShader(kDlaaDisplaysCS, sizeof(kDlaaDisplaysCS), nullptr, &g_dispCs)) ||
        FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_dispCb))) {
        Log("DLAA: the displays shader could not be made; the displays stay as DLSS made them");
        g_dispFailed = true;
        SafeRelease(g_dispCs);
        SafeRelease(g_dispCb);
        return false;
    }
    return true;
}

bool EnsureMaskShader() {
    if (g_maskCs && g_maskCb) return true;
    if (g_maskFailed) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_dev->CreateComputeShader(kDlaaMaskCS, sizeof(kDlaaMaskCS), nullptr, &g_maskCs)) ||
        FAILED(g_dev->CreateBuffer(&bd, nullptr, &g_maskCb))) {
        Log("DLAA: the bias mask shader could not be made; no mask");
        g_maskFailed = true;
        SafeRelease(g_maskCs);
        SafeRelease(g_maskCb);
        return false;
    }
    g_maskCbValue = -1;
    g_maskCbBits = 0;
    return true;
}

ID3D11Texture2D* TexOf(ID3D11View* v) {
    if (!v) return nullptr;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (!r) return nullptr;
    ID3D11Texture2D* t = nullptr;
    if (FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) t = nullptr;
    r->Release();
    return t;
}

// ---------------------------------------------------------------- shot-frame measurement
// In a quad shot frame ([quad] shot_key) each view's TAA resolve is measured once: luminance of the input color and of
// the output (DLSS or the game's TAA), the brightest input pixels and the stencil bits the game's TAA reads. Shows
// whether DLSS loses highlight energy (dlaa-plan D4, test 2). Stalls the frame (read back), so only then.
std::atomic<bool> g_shot{false};
unsigned g_shotViews = 0;  // views measured in this shot frame (bit per view)
struct PendingTaa {        // the game's TAA resolve of a shot frame: its target is read at the next draw
    ID3D11Texture2D* in = nullptr;
    ID3D11Texture2D* stencil = nullptr;
    ID3D11Texture2D* target = nullptr;
    int view = 0;
};
PendingTaa g_pend;

bool ShotWanted(int view) { return g_shot.load(std::memory_order_relaxed) && !(g_shotViews & (1u << view)); }

ID3D11Texture2D* StagingCopy(ID3D11DeviceContext* c, ID3D11Texture2D* src) {
    if (!src) return nullptr;
    D3D11_TEXTURE2D_DESC d;
    src->GetDesc(&d);
    if (d.SampleDesc.Count != 1) return nullptr;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    ID3D11Texture2D* s = nullptr;
    if (!dev || FAILED(dev->CreateTexture2D(&d, nullptr, &s))) s = nullptr;
    SafeRelease(dev);
    if (s) c->CopyResource(s, src);
    return s;
}

float Float11(uint32_t v) {
    const uint32_t e = v >> 6, m = v & 63;
    if (e == 0) return std::ldexp((float)m / 64.0f, -14);
    if (e == 31) return 65024.0f;
    return std::ldexp(1.0f + (float)m / 64.0f, (int)e - 15);
}

float Float10(uint32_t v) {
    const uint32_t e = v >> 5, m = v & 31;
    if (e == 0) return std::ldexp((float)m / 32.0f, -14);
    if (e == 31) return 64512.0f;
    return std::ldexp(1.0f + (float)m / 32.0f, (int)e - 15);
}

float LumaR11G11B10(uint32_t p) {
    return 0.2126f * Float11(p & 0x7FF) + 0.7152f * Float11((p >> 11) & 0x7FF) + 0.0722f * Float10(p >> 22);
}

struct LumStats {
    static constexpr int kBins = 400;  // log2 luminance from -25 to +25, 8 bins per stop
    double sum = 0;
    uint64_t n = 0;
    float max = 0;
    std::vector<uint32_t> hist = std::vector<uint32_t>(kBins);
    void Add(float l) {
        sum += l;
        ++n;
        max = std::max(max, l);
        const int b = l > 0 ? (int)std::floor((std::log2(l) + 25.0f) * 8.0f) : 0;
        ++hist[std::clamp(b, 0, kBins - 1)];
    }
    float Mean() const { return n ? (float)(sum / (double)n) : 0; }
    float Pct(double p) const {  // upper edge of the bin holding the p-quantile
        uint64_t want = (uint64_t)(p * (double)n), seen = 0;
        for (int b = 0; b < kBins; ++b) {
            seen += hist[b];
            if (seen > want) return std::exp2((float)(b + 1) / 8.0f - 25.0f);
        }
        return max;
    }
};

void MeasureShot(ID3D11DeviceContext* c, int view, const char* mode, ID3D11Texture2D* sIn, ID3D11Texture2D* sSt,
                 ID3D11Texture2D* sOut) {
    if (!sIn || !sOut) return;
    D3D11_TEXTURE2D_DESC di, dout, ds{};
    sIn->GetDesc(&di);
    sOut->GetDesc(&dout);
    if (di.Format != DXGI_FORMAT_R11G11B10_FLOAT || dout.Format != DXGI_FORMAT_R11G11B10_FLOAT ||
        di.Width != dout.Width || di.Height != dout.Height) {
        Log("DLAA shot %s (%s): formats or sizes not as expected (%d %ux%u, %d %ux%u)", kViewName[view], mode,
            (int)di.Format, di.Width, di.Height, (int)dout.Format, dout.Width, dout.Height);
        return;
    }
    bool stencilOk = false;
    if (sSt) {
        sSt->GetDesc(&ds);
        stencilOk = ds.Format >= DXGI_FORMAT_R16G16B16A16_TYPELESS && ds.Format <= DXGI_FORMAT_R16G16B16A16_SINT &&
                    ds.Width == di.Width && ds.Height == di.Height;
    }
    D3D11_MAPPED_SUBRESOURCE mi{}, mo{}, ms{};
    if (FAILED(c->Map(sIn, 0, D3D11_MAP_READ, 0, &mi))) return;
    if (FAILED(c->Map(sOut, 0, D3D11_MAP_READ, 0, &mo))) {
        c->Unmap(sIn, 0);
        return;
    }
    if (stencilOk && FAILED(c->Map(sSt, 0, D3D11_MAP_READ, 0, &ms))) stencilOk = false;
    const UINT w = di.Width, h = di.Height;
    auto pin = [&](UINT x, UINT y) { return ((const uint32_t*)((const uint8_t*)mi.pData + (size_t)y * mi.RowPitch))[x]; };
    auto pout = [&](UINT x, UINT y) { return ((const uint32_t*)((const uint8_t*)mo.pData + (size_t)y * mo.RowPitch))[x]; };
    auto sten = [&](UINT x, UINT y) {
        return (uint32_t)((const uint16_t*)((const uint8_t*)ms.pData + (size_t)y * ms.RowPitch))[x * 4 + 3] >> 8;
    };
    LumStats li, lo;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            li.Add(LumaR11G11B10(pin(x, y)));
            lo.Add(LumaR11G11B10(pout(x, y)));
        }
    const float t99 = li.Pct(0.99), t999 = li.Pct(0.999);
    double b99i = 0, b99o = 0, b999i = 0, b999o = 0, s2i = 0, s2o = 0, d2 = 0, dn = 0, sni = 0;
    std::vector<uint32_t> valCount(stencilOk ? 65536 : 0);
    std::vector<double> valLum(stencilOk ? 65536 : 0);
    uint64_t n2 = 0, n4 = 0;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const float a = LumaR11G11B10(pin(x, y)), b = LumaR11G11B10(pout(x, y));
            if (a >= t99) {
                b99i += a;
                b99o += b;
            }
            if (a >= t999) {
                b999i += a;
                b999o += b;
            }
            if (!stencilOk) continue;
            const uint32_t full = ((const uint16_t*)((const uint8_t*)ms.pData + (size_t)y * ms.RowPitch))[x * 4 + 3];
            ++valCount[full];
            valLum[full] += a;
            const uint32_t s = sten(x, y);
            if (s & 2) {
                ++n2;
                s2i += a;
                s2o += b;
                d2 += std::fabs(b - a);
            } else {
                dn += std::fabs(b - a);
                sni += a;
            }
            if (s & 4) ++n4;
        }
    if (stencilOk) c->Unmap(sSt, 0);
    c->Unmap(sOut, 0);
    c->Unmap(sIn, 0);
    const double px = (double)w * h;
    auto ratio = [](double o, double i) { return i > 0 ? o / i : 0.0; };
    Log("DLAA shot %s (%s, %ux%u): input luminance mean %.4f, p50 %.4f, p99 %.3f, p99.9 %.3f, max %.1f; output mean %.4f "
        "(output/input %.3f), p50 %.4f, p99 %.3f, p99.9 %.3f, max %.1f; brightest 1%% of the input pixels: output/input "
        "%.3f, brightest 0.1%%: %.3f",
        kViewName[view], mode, w, h, li.Mean(), li.Pct(0.5), t99, t999, li.max, lo.Mean(), ratio(lo.Mean(), li.Mean()),
        lo.Pct(0.5), lo.Pct(0.99), lo.Pct(0.999), lo.max, ratio(b99o, b99i), ratio(b999o, b999i));
    if (stencilOk)
        Log("DLAA shot %s (%s): stencil bit 0x200 (the game's short TAA history) %.1f%% of the pixels, their output/input "
            "%.3f, their mean |output - input| / mean input %.3f (other pixels %.3f); bit 0x400 %.1f%%",
            kViewName[view], mode, 100.0 * (double)n2 / px, ratio(s2o, s2i), ratio(d2, s2i), ratio(dn, sni),
            100.0 * (double)n4 / px);
    else
        Log("DLAA shot %s (%s): no stencil statistics (format %d)", kViewName[view], mode, (int)ds.Format);
    if (stencilOk) {
        // The most common full stencil values (high byte = class: 0x86 the player's car, 0x88 displays and mirrors).
        std::vector<uint32_t> order;
        for (uint32_t v = 0; v < 65536; ++v)
            if (valCount[v]) order.push_back(v);
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return valCount[a] > valCount[b]; });
        std::string list;
        for (size_t i = 0; i < order.size() && i < 16; ++i) {
            const uint32_t v = order[i];
            char buf[96];
            snprintf(buf, sizeof(buf), "%s0x%04X %.2f%% (input %.3f)", i ? "; " : "", v,
                     100.0 * (double)valCount[v] / px, valLum[v] / (double)valCount[v]);
            list += buf;
        }
        Log("DLAA shot %s: %zu stencil values, the most common: %s", kViewName[view], order.size(), list.c_str());
    }
}

// Shot frame with DLSS SR (S2.4): the stencil classes (high byte) of the slice the displays pass and the mask read, at
// the render size `w` x `h`, and how many pixels and where have all of `bits` (the displays). Stalls the frame.
void MeasureDisplays(ID3D11DeviceContext* c, int view, ID3D11Texture2D* stencil, UINT slice, UINT w, UINT h,
                     uint32_t bits, bool passOn) {
    if (!stencil) return;
    D3D11_TEXTURE2D_DESC ds;
    stencil->GetDesc(&ds);
    if (ds.Width < w || ds.Height < h || slice >= ds.ArraySize || ds.SampleDesc.Count != 1 ||
        ds.Format < DXGI_FORMAT_R16G16B16A16_TYPELESS || ds.Format > DXGI_FORMAT_R16G16B16A16_SINT) {
        Log("DLAA shot %s: stencil classes not measured (stencil %ux%u x%u format %d, slice %u, render size %ux%u)",
            kViewName[view], ds.Width, ds.Height, ds.ArraySize, (int)ds.Format, slice, w, h);
        return;
    }
    D3D11_TEXTURE2D_DESC sd = ds;  // one slice, mip 0
    sd.ArraySize = 1;
    sd.MipLevels = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* ss = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&sd, nullptr, &ss))) ss = nullptr;
    if (ss) c->CopySubresourceRegion(ss, 0, 0, 0, 0, stencil, D3D11CalcSubresource(0, slice, ds.MipLevels), nullptr);
    D3D11_MAPPED_SUBRESOURCE ms{};
    if (ss && SUCCEEDED(c->Map(ss, 0, D3D11_MAP_READ, 0, &ms))) {
        uint64_t on = 0, cls[256] = {};
        UINT x0 = w, y0 = h, x1 = 0, y1 = 0;
        for (UINT y = 0; y < h; ++y) {
            const uint16_t* rs = (const uint16_t*)((const uint8_t*)ms.pData + (size_t)y * ms.RowPitch);
            for (UINT x = 0; x < w; ++x) {
                const uint32_t k = rs[x * 4 + 3] >> 8;
                ++cls[k];
                if ((k & bits) != bits) continue;
                ++on;
                x0 = std::min(x0, x);
                y0 = std::min(y0, y);
                x1 = std::max(x1, x);
                y1 = std::max(y1, y);
            }
        }
        c->Unmap(ss, 0);
        const double px = (double)w * h;
        std::vector<int> order;
        for (int k = 0; k < 256; ++k)
            if (cls[k]) order.push_back(k);
        std::sort(order.begin(), order.end(), [&](int a, int b) { return cls[a] > cls[b]; });
        std::string list;
        for (size_t i = 0; i < order.size() && i < 12; ++i) {
            char buf[48];
            snprintf(buf, sizeof(buf), "%s0x%02X %.2f%%", i ? "; " : "", order[i], 100.0 * (double)cls[order[i]] / px);
            list += buf;
        }
        Log("DLAA shot %s: displays pass %s on %s (0x%02X), render size %ux%u, stencil slice %u of %ux%u x%u: %.2f%% of "
            "the pixels, in x %u..%u y %u..%u; stencil classes: %s",
            kViewName[view], passOn ? "on" : "off", MaskBitsText(bits), bits, w, h, slice, ds.Width, ds.Height,
            ds.ArraySize, 100.0 * (double)on / px, on ? x0 : 0, on ? x1 : 0, on ? y0 : 0, on ? y1 : 0, list.c_str());
    } else {
        Log("DLAA shot %s: stencil not read back", kViewName[view]);
    }
    SafeRelease(ss);
}

void ReleasePending() {
    SafeRelease(g_pend.in);
    SafeRelease(g_pend.stencil);
    SafeRelease(g_pend.target);
}

// ---------------------------------------------------------------- DLSS SR: carry clones into the originals

// A texture the passes after the TAA resolve need (clones::CarryList) is stretched from its clone at the render size
// into the original at the eye size (shaders/sr.hlsl): colors linear, 16-bit one-channel color targets through a cubic
// B-spline, other one-channel data and depth from the nearest texel, depth through SV_Depth (no stencil: the scene's
// depth has none). Views per pair, made once per clone generation.
struct CarryViews {
    ID3D11Resource* src = nullptr;  // clone (only compared)
    ID3D11Resource* dst = nullptr;  // original (only compared)
    UINT srcSlice = 0, dstSlice = 0;  // B20 K5b: the slices of three-slice arrays (clones::CarryList)
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    bool linear = false;
    bool smooth = false;  // through the B-spline (with the linear sampler)
    bool skip = false;    // cannot be carried (logged once)
    UINT w = 0, h = 0;
};
std::vector<CarryViews> g_carry;
uint32_t g_carryGen = 0;
ID3D11VertexShader* g_carryVs = nullptr;
ID3D11PixelShader* g_carryColorPs = nullptr;
ID3D11PixelShader* g_carryDepthPs = nullptr;
ID3D11PixelShader* g_carrySmoothPs = nullptr;
ID3D11SamplerState* g_carryLinear = nullptr;
ID3D11SamplerState* g_carryPoint = nullptr;
ID3D11RasterizerState* g_carryRs = nullptr;
ID3D11DepthStencilState* g_carryDepthWrite = nullptr;
ID3D11DepthStencilState* g_carryNoDepth = nullptr;
bool g_carryFailed = false;
uint64_t g_carried = 0, g_carryFrames = 0, g_lastCarried = 0, g_lastCarryFrames = 0;
bool g_carryListLogged = false;

void DropCarryViews() {
    for (CarryViews& v : g_carry) {
        SafeRelease(v.srv);
        SafeRelease(v.rtv);
        SafeRelease(v.dsv);
    }
    g_carry.clear();
}

void DropCarry() {
    DropCarryViews();
    SafeRelease(g_carryVs);
    SafeRelease(g_carryColorPs);
    SafeRelease(g_carryDepthPs);
    SafeRelease(g_carrySmoothPs);
    SafeRelease(g_carryLinear);
    SafeRelease(g_carryPoint);
    SafeRelease(g_carryRs);
    SafeRelease(g_carryDepthWrite);
    SafeRelease(g_carryNoDepth);
    g_carryFailed = false;
    g_carryListLogged = false;
}

bool EnsureCarry() {
    if (g_carryVs) return true;
    if (g_carryFailed) return false;
    D3D11_SAMPLER_DESC sd{};
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    D3D11_SAMPLER_DESC sp = sd;
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    D3D11_DEPTH_STENCIL_DESC dw{};
    dw.DepthEnable = TRUE;
    dw.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dw.DepthFunc = D3D11_COMPARISON_ALWAYS;
    D3D11_DEPTH_STENCIL_DESC dn{};
    dn.DepthEnable = FALSE;
    dn.DepthFunc = D3D11_COMPARISON_ALWAYS;
    const bool ok = SUCCEEDED(g_dev->CreateVertexShader(kSrVS, sizeof(kSrVS), nullptr, &g_carryVs)) &&
                    SUCCEEDED(g_dev->CreatePixelShader(kSrColorPS, sizeof(kSrColorPS), nullptr, &g_carryColorPs)) &&
                    SUCCEEDED(g_dev->CreatePixelShader(kSrDepthPS, sizeof(kSrDepthPS), nullptr, &g_carryDepthPs)) &&
                    SUCCEEDED(g_dev->CreatePixelShader(kSrSmoothPS, sizeof(kSrSmoothPS), nullptr, &g_carrySmoothPs)) &&
                    SUCCEEDED(g_dev->CreateSamplerState(&sd, &g_carryLinear)) &&
                    SUCCEEDED(g_dev->CreateSamplerState(&sp, &g_carryPoint)) &&
                    SUCCEEDED(g_dev->CreateRasterizerState(&rd, &g_carryRs)) &&
                    SUCCEEDED(g_dev->CreateDepthStencilState(&dw, &g_carryDepthWrite)) &&
                    SUCCEEDED(g_dev->CreateDepthStencilState(&dn, &g_carryNoDepth));
    if (!ok) {
        Log("DLAA: DLSS SR: the carry shaders could not be made; the passes after TAA see stale targets");
        DropCarry();
        g_carryFailed = true;
    }
    return ok;
}

// The typed format to read a texture of format f through a shader view.
DXGI_FORMAT ReadFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
        default: return f;
    }
}

DXGI_FORMAT DepthFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_D16_UNORM;
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        default: return f;
    }
}

bool IsIntFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
        case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SINT: return true;
        default: return false;
    }
}

bool IsLinearColor(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM: return true;
        default: return false;
    }
}

// One-channel 16-bit color the game renders as float or unorm (the god ray mask, a quarter of the scene): the typed
// format it renders through, for the B-spline carry; unknown for anything else. From the nearest texel the mask's texels
// become blocks of 1 / render scale pixels around the sun, and a linear carry leaves corners at the texel edges in the
// contour where the sun's glow saturates.
DXGI_FORMAT SmoothOneChannel(ID3D11Texture2D* src, const D3D11_TEXTURE2D_DESC& sd) {
    if (!(sd.BindFlags & D3D11_BIND_RENDER_TARGET)) return DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT f = sd.Format;
    if (f == DXGI_FORMAT_R16_TYPELESS) f = clones::TargetViewFormat(src);
    return f == DXGI_FORMAT_R16_FLOAT || f == DXGI_FORMAT_R16_UNORM ? f : DXGI_FORMAT_UNKNOWN;
}

// `exactFmt` (unknown: none): the typed format the game reads `src` through, carried bit for bit in it from the nearest
// texel (the TAA resolve's normal/stencil: a typeless texture the game views as UNORM, stencil bits in .w).
CarryViews* CarryViewsFor(ID3D11Texture2D* src, ID3D11Resource* dstRes, UINT srcSlice, UINT dstSlice,
                          DXGI_FORMAT exactFmt) {
    for (CarryViews& v : g_carry)
        if (v.src == src && v.dst == dstRes && v.srcSlice == srcSlice && v.dstSlice == dstSlice) return &v;
    if (g_carry.size() >= 64) return nullptr;
    g_carry.push_back(CarryViews{});
    CarryViews& v = g_carry.back();
    v.src = src;
    v.dst = dstRes;
    v.srcSlice = srcSlice;
    v.dstSlice = dstSlice;
    ID3D11Texture2D* dst = nullptr;
    D3D11_TEXTURE2D_DESC sd{}, dd{};
    src->GetDesc(&sd);
    const char* why = nullptr;
    bool exact = false;
    DXGI_FORMAT smooth = DXGI_FORMAT_UNKNOWN;
    if (FAILED(dstRes->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&dst)) || !dst) {
        why = "not a 2D texture";
    } else {
        dst->GetDesc(&dd);
        const bool depth = (dd.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
        exact = !depth && exactFmt != DXGI_FORMAT_UNKNOWN && sd.Format == dd.Format && IsTypeless(sd.Format) &&
                !IsIntFormat(exactFmt);
        smooth = !depth && !exact && sd.Format == dd.Format ? SmoothOneChannel(src, sd) : DXGI_FORMAT_UNKNOWN;
        const DXGI_FORMAT rf = exact ? exactFmt : smooth != DXGI_FORMAT_UNKNOWN ? smooth : ReadFormat(sd.Format);
        if (sd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1)
            why = "multisampled";
        // B20 K5b: a slice of a three-slice array (a focus scene clone of ours, focus's slice of an engine array)
        else if ((sd.ArraySize != 1 && srcSlice >= sd.ArraySize) || (sd.ArraySize == 1 && srcSlice) ||
                 (dd.ArraySize != 1 && dstSlice >= dd.ArraySize) || (dd.ArraySize == 1 && dstSlice))
            why = "a texture array";
        else if (!(sd.BindFlags & D3D11_BIND_SHADER_RESOURCE))
            why = "no shader view on the clone";
        else if (IsIntFormat(rf))
            why = "an integer format";
        else if (!depth && !(dd.BindFlags & D3D11_BIND_RENDER_TARGET))
            why = "neither a render target nor a depth target";
        if (!why) {
            D3D11_SHADER_RESOURCE_VIEW_DESC s{};
            s.Format = rf;
            if (sd.ArraySize != 1) {
                s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                s.Texture2DArray = {0, 1, srcSlice, 1};
            } else {
                s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                s.Texture2D.MipLevels = 1;
            }
            HRESULT hr = g_dev->CreateShaderResourceView(src, &s, &v.srv);
            if (SUCCEEDED(hr) && depth) {
                D3D11_DEPTH_STENCIL_VIEW_DESC d{};
                d.Format = DepthFormat(dd.Format);
                if (dd.ArraySize != 1) {
                    d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
                    d.Texture2DArray = {0, dstSlice, 1};
                } else {
                    d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                }
                hr = g_dev->CreateDepthStencilView(dst, &d, &v.dsv);
            } else if (SUCCEEDED(hr)) {
                D3D11_RENDER_TARGET_VIEW_DESC r{};
                r.Format = exact ? exactFmt : smooth != DXGI_FORMAT_UNKNOWN ? smooth : ReadFormat(dd.Format);
                if (dd.ArraySize != 1) {
                    r.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                    r.Texture2DArray = {0, dstSlice, 1};
                } else {
                    r.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                }
                hr = g_dev->CreateRenderTargetView(dst, &r, &v.rtv);
            }
            if (FAILED(hr)) why = "its views could not be made";
            v.smooth = !depth && !exact && smooth != DXGI_FORMAT_UNKNOWN;
            v.linear = v.smooth || (!depth && !exact && IsLinearColor(rf));
            v.w = dd.Width;
            v.h = dd.Height;
        }
    }
    if (why) {
        v.skip = true;
        SafeRelease(v.srv);
        SafeRelease(v.rtv);
        SafeRelease(v.dsv);
    }
    Log("DLAA: DLSS SR: carry %ux%u fmt %d%s -> %ux%u fmt %d%s (%s%s): %s", sd.Width, sd.Height, (int)sd.Format,
        sd.ArraySize != 1 ? (" slice " + std::to_string(srcSlice)).c_str() : "", dd.Width, dd.Height, (int)dd.Format,
        dd.ArraySize != 1 ? (" slice " + std::to_string(dstSlice)).c_str() : "",
        v.dsv ? "depth" : v.smooth ? "B-spline" : v.linear ? "linear" : "nearest",
        exact                             ? (", the TAA resolve's view format " + std::to_string((int)exactFmt)).c_str()
        : smooth != DXGI_FORMAT_UNKNOWN ? (", one channel as the game's target format " + std::to_string((int)smooth)).c_str()
                                          : "",
        why ? why : "ok");
    if (!why && dd.MipLevels > 1) Log("DLAA: DLSS SR: only mip 0 of that texture is carried (%u mips)", dd.MipLevels);
    SafeRelease(dst);
    return &v;
}

// In DLSS's context state (the engine's state stays untouched).
void Carry(ID3D11DeviceContext* c) {
    ID3D11Texture2D* clone[24] = {};
    ID3D11Resource* orig[24] = {};
    UINT srcSlice[24] = {}, dstSlice[24] = {};
    const int n = clones::CarryList(clone, orig, 24, srcSlice, dstSlice);
    if (!n || !g_ctx1 || !EnsureCarry()) return;
    // The TAA resolve's normal/stencil (t4) and the format the game reads it through (its bindings are still in).
    ID3D11Resource* ns = nullptr;  // only compared
    DXGI_FORMAT nsFmt = DXGI_FORMAT_UNKNOWN;
    {
        ID3D11ShaderResourceView* v = nullptr;
        c->PSGetShaderResources(4, 1, &v);
        if (v) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            v->GetDesc(&vd);
            nsFmt = vd.Format;
            v->GetResource(&ns);
            if (ns) ns->Release();
            v->Release();
        }
    }
    const uint32_t gen = clones::Generation() * 977u + gpu::Generation();
    if (gen != g_carryGen) {
        DropCarryViews();
        g_carryGen = gen;
    }
    ++g_carryFrames;
    ID3DDeviceContextState* prev = nullptr;
    g_ctx1->SwapDeviceContextState(g_ctxState, &prev);
    t_inside = true;
    Protect("carry", [&] {
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->IASetInputLayout(nullptr);
        c->VSSetShader(g_carryVs, nullptr, 0);
        c->RSSetState(g_carryRs);
        c->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        for (int i = 0; i < n; ++i) {
            CarryViews* v = CarryViewsFor(clone[i], orig[i], srcSlice[i], dstSlice[i],
                                          (ID3D11Resource*)clone[i] == ns ? nsFmt : DXGI_FORMAT_UNKNOWN);
            if (!v || v->skip) continue;
            D3D11_VIEWPORT vp{0, 0, (float)v->w, (float)v->h, 0, 1};
            c->RSSetViewports(1, &vp);
            if (v->dsv) {
                c->OMSetRenderTargets(0, nullptr, v->dsv);
                c->OMSetDepthStencilState(g_carryDepthWrite, 0);
                c->PSSetShader(g_carryDepthPs, nullptr, 0);
                c->PSSetSamplers(0, 1, &g_carryPoint);
            } else {
                c->OMSetRenderTargets(1, &v->rtv, nullptr);
                c->OMSetDepthStencilState(g_carryNoDepth, 0);
                c->PSSetShader(v->smooth ? g_carrySmoothPs : g_carryColorPs, nullptr, 0);
                c->PSSetSamplers(0, 1, v->linear ? &g_carryLinear : &g_carryPoint);
            }
            c->PSSetShaderResources(0, 1, &v->srv);
            c->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            c->PSSetShaderResources(0, 1, &none);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            ++g_carried;
        }
    });
    t_inside = false;
    g_ctx1->SwapDeviceContextState(prev, nullptr);
    SafeRelease(prev);
    if (!g_carryListLogged) {
        g_carryListLogged = true;
        Log("DLAA: DLSS SR: %d textures carried from the clones into the originals at each TAA resolve", n);
    }
}

// One DLSS feature per view, motion vector texture (the engine keeps one per view slot; taa_views adds the focus ones)
// and size. The view keeps the focus histories apart even when the focus groups share a texture (taa_views off).
// DLSS SR (sr.h): the quality mode whose scale is nearest to render / output (DLSS takes render sizes around it).
NVSDK_NGX_PerfQuality_Value QualityFor(UINT w, UINT ow) {
    const double r = ow ? (double)w / ow : 1.0;
    if (r >= 0.99) return NVSDK_NGX_PerfQuality_Value_DLAA;
    if (r >= 0.625) return NVSDK_NGX_PerfQuality_Value_MaxQuality;  // 0.667
    if (r >= 0.54) return NVSDK_NGX_PerfQuality_Value_Balanced;     // 0.58
    if (r >= 0.42) return NVSDK_NGX_PerfQuality_Value_MaxPerf;      // 0.5
    return NVSDK_NGX_PerfQuality_Value_UltraPerformance;           // 0.333
}

const char* QualityName(NVSDK_NGX_PerfQuality_Value q) {
    switch (q) {
        case NVSDK_NGX_PerfQuality_Value_DLAA: return "DLAA";
        case NVSDK_NGX_PerfQuality_Value_MaxQuality: return "Quality";
        case NVSDK_NGX_PerfQuality_Value_Balanced: return "Balanced";
        case NVSDK_NGX_PerfQuality_Value_MaxPerf: return "Performance";
        case NVSDK_NGX_PerfQuality_Value_UltraPerformance: return "Ultra Performance";
        default: return "?";
    }
}

// FSR (g_fsr): `colour` and `output` are the shared textures' typed formats.
Feature* FeatureFor(ID3D11DeviceContext* c, int view, uintptr_t key, UINT w, UINT h, UINT ow, UINT oh, DXGI_FORMAT colour,
                    DXGI_FORMAT output) {
    const Config& cfg = Cfg();
    // DLSS measures the exposure itself (preset L always does): a fixed one does not follow the light, and in a dark
    // scene DLSS then keeps stale history in dark detail (ghosting behind cars).
    int flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    if (cfg.dlaaMvJittered) flags |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    const int preset = g_fsr ? 0 : PresetFor(view);
    // Features of this view that another one replaced and that have not run for a while go (VRAM).
    const uint64_t frame = g_frame.load();
    for (auto it = g_feat.begin(); it != g_feat.end();) {
        const bool same = it->key == key && it->w == w && it->h == h && it->ow == ow && it->oh == oh &&
                          it->fsrBackend == g_fsr;
        if (it->view != view || same || it->lastFrame + kFeatureIdleFrames >= frame) {
            ++it;
            continue;
        }
        Log("DLAA: %s for %s, motion vectors %p (%ux%u -> %ux%u) released: not run for %llu frames, the view "
            "now runs %ux%u -> %ux%u",
            it->fsrBackend ? "FSR view" : "DLSS feature", kViewName[view], (void*)it->key, it->w, it->h, it->ow, it->oh,
            (unsigned long long)(frame - it->lastFrame), w, h, ow, oh);
        ReleaseFeature(*it);
        it = g_feat.erase(it);
        g_featCount = g_feat.size();
    }
    Feature* f = nullptr;
    for (Feature& x : g_feat)
        if (x.view == view && x.key == key && x.w == w && x.h == h && x.ow == ow && x.oh == oh && x.fsrBackend == g_fsr)
            f = &x;
    if (f && (f->handle || f->fsr) && f->flags == flags && f->preset == preset) return f;
    if (!f) {
        if (g_feat.size() >= 8) {  // the one that ran longest ago goes, not one another view still runs
            auto lru = std::min_element(g_feat.begin(), g_feat.end(),
                                        [](const Feature& a, const Feature& b) { return a.lastFrame < b.lastFrame; });
            Log("DLAA: %s for %s, motion vectors %p (%ux%u -> %ux%u) released: %zu features in use",
                lru->fsrBackend ? "FSR view" : "DLSS feature", kViewName[lru->view], (void*)lru->key, lru->w, lru->h, lru->ow, lru->oh, g_feat.size());
            ReleaseFeature(*lru);
            g_feat.erase(lru);
        }
        g_feat.push_back(Feature{});
        f = &g_feat.back();
        f->view = view;
        f->key = key;
        f->w = w;
        f->h = h;
        f->ow = ow;
        f->oh = oh;
        f->fsrBackend = g_fsr;
    }
    ReleaseFeature(*f);
    if (g_fsr) {
        fsr::CreateInfo ci;
        ci.width = w, ci.height = h, ci.outWidth = ow, ci.outHeight = oh;
        ci.colour = colour;
        ci.output = output;
        ci.mvJittered = cfg.dlaaMvJittered;
        unsigned result = 0;
        f->fsr = fsr::Create(ci, result);
        ID3D11Texture2D* depth = f->fsr ? fsr::TexturesOf(f->fsr).depth : nullptr;
        if (depth && FAILED(g_dev->CreateUnorderedAccessView(depth, nullptr, &f->fsrDepthUav))) f->fsrDepthUav = nullptr;
        if (!f->fsr || !f->fsrDepthUav) {
            Log("DLAA: FSR view for %s, motion vectors %p (%ux%u -> %ux%u, colour format %d, output format %d) "
                "failed: 0x%08X",
                kViewName[view], (void*)key, w, h, ow, oh, (int)colour, (int)output, result);
            ReleaseFeature(*f);
            return nullptr;
        }
        f->flags = flags;
        f->preset = preset;
        f->fresh = true;
        Log("DLAA: FSR view for %s, motion vectors %p created (%ux%u -> %ux%u, %s)", kViewName[view], (void*)key, w, h,
            ow, oh, fsr::ProviderInUse().c_str());
        g_featCount = g_feat.size();
        return f;
    }
    for (const char* hint : {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                             NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
                             NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                             NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance})
        NVSDK_NGX_Parameter_SetUI(g_params, hint, (unsigned)preset);
    const NVSDK_NGX_PerfQuality_Value quality = QualityFor(w, ow);
    NVSDK_NGX_DLSS_Create_Params cp{};
    cp.Feature.InWidth = w;
    cp.Feature.InHeight = h;
    cp.Feature.InTargetWidth = ow;
    cp.Feature.InTargetHeight = oh;
    cp.Feature.InPerfQualityValue = quality;
    cp.InFeatureCreateFlags = flags;
    g_ngxView = view;
    g_ngxMode = ngxlog::ModeTag((int)quality);
    NVSDK_NGX_Result r = NGX_D3D11_CREATE_DLSS_EXT(c, &f->handle, g_params, &cp);
    g_ngxMode = nullptr;
    if (NVSDK_NGX_FAILED(r) || !f->handle) {
        Log("DLAA: DLSS feature for %s, motion vectors %p (%ux%u -> %ux%u, %s, flags 0x%X, preset %d) failed: %s",
            kViewName[view], (void*)key, w, h, ow, oh, QualityName(quality), flags, preset, ResultText(r).c_str());
        f->handle = nullptr;
        return nullptr;
    }
    f->flags = flags;
    f->preset = preset;
    f->fresh = true;
    Log("DLAA: DLSS feature for %s, motion vectors %p created (%ux%u -> %ux%u, %s, flags 0x%X, preset %d)",
        kViewName[view], (void*)key, w, h, ow, oh, QualityName(quality), flags, preset);
    g_featCount = g_feat.size();
    return f;
}

void ResetAllLocked() {
    for (Feature& f : g_feat) f.fresh = true;
}

// FSR's GPU time per view (kViewName), summed on the render thread (CollectFsr), read by LogStats under g_sm.
double g_fsrMsSum[kViews] = {};
unsigned g_fsrMsCount[kViews] = {};

// Once a frame on the render thread: released FSR views destroyed, the views' GPU times taken.
void CollectFsr() {
    if (!g_fsrReady) return;
    fsr::Collect();
    std::lock_guard lock(g_sm);
    for (Feature& f : g_feat) {
        if (!f.fsr) continue;
        const double ms = fsr::TakeGpuMs(f.fsr);
        if (ms <= 0) continue;
        g_fsrMsSum[f.view] += ms;
        ++g_fsrMsCount[f.view];
    }
}

// FSR in place of DLSS's evaluation, in DLAA's context state: the colour and the motion vectors copied into FSR's
// shared textures, the linear depth converted into them (CSFsrDepth), FSR run on our D3D12 device and its output copied
// into `out`. The rest (cockpit, displays pass, NR, the copy into the target) is the same as with DLSS.
bool EvaluateFsr(ID3D11DeviceContext* c, Feature& f, int view, ID3D11Resource* colour, ID3D11ShaderResourceView* depthSrv,
                 ID3D11Resource* mv, ID3D11Texture2D* out, UINT iw, UINT ih, float jx, float jy, bool reset) {
    const fsr::Textures t = fsr::TexturesOf(f.fsr);
    if (!t.colour || !t.vectors || !t.output || !f.fsrDepthUav || !EnsureFsrDepthShader()) return false;
    const D3D11_BOX box{0, 0, 0, iw, ih, 1};
    c->CopySubresourceRegion(t.colour, 0, 0, 0, 0, colour, 0, &box);
    c->CopySubresourceRegion(t.vectors, 0, 0, 0, 0, mv, 0, &box);
    const Config& cfg = Cfg();
    ID3D11Buffer* const gameFar = cfg.dlaaFsrFar > 0 ? nullptr : farplane::Buffer();
    const FsrDepthParams p{cfg.dlaaFsrNear, cfg.dlaaFsrFar > 0 ? cfg.dlaaFsrFar : farplane::kTrackFar, gameFar != nullptr, 0};
    if (memcmp(&p, &g_fsrDepthNow, sizeof(p)) != 0) {
        c->UpdateSubresource(g_fsrDepthCb, 0, nullptr, &p, 0, 0);
        g_fsrDepthNow = p;
        if (gameFar)
            Log("DLAA: FSR's depth in metres by the game's far plane");
        else
            Log("DLAA: FSR's depth in metres by a far plane of %.0f m (%s)", p.farM,
                cfg.dlaaFsrFar > 0 ? "[dlaa] fsr_far" : "the game's was not found yet");
    }
    c->CSSetShader(g_fsrDepthCs, nullptr, 0);
    ID3D11Buffer* const cbs[2] = {g_fsrDepthCb, gameFar};
    c->CSSetConstantBuffers(3, 2, cbs);
    c->CSSetShaderResources(5, 1, &depthSrv);
    c->CSSetUnorderedAccessViews(2, 1, &f.fsrDepthUav, nullptr);
    c->Dispatch((iw + 7) / 8, (ih + 7) / 8, 1);
    ID3D11ShaderResourceView* noSrv = nullptr;
    ID3D11UnorderedAccessView* noUav = nullptr;
    c->CSSetShaderResources(5, 1, &noSrv);
    c->CSSetUnorderedAccessViews(2, 1, &noUav, nullptr);
    c->CSSetShader(nullptr, nullptr, 0);
    fsr::Evaluation e;
    e.width = iw;
    e.height = ih;
    e.jitterX = jx;
    e.jitterY = jy;
    // The engine stores uv now - uv before; FSR wants the offset to the previous position in pixels, as DLSS.
    e.mvScaleX = -(float)iw;
    e.mvScaleY = -(float)ih;
    e.reset = reset;
    e.cameraNear = cfg.dlaaFsrNear;
    e.cameraFar = p.farM;  // not used: the depth has an infinite far plane
    float fov = 0;
    e.fovY = view >= 1 && quad::ViewFovY(view - 1, fov) ? fov : 1.55f;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (f.fsrLastQpc && freq.QuadPart)
        e.frameMs = std::clamp((float)((now.QuadPart - f.fsrLastQpc) * 1000.0 / (double)freq.QuadPart), 1.0f, 100.0f);
    f.fsrLastQpc = now.QuadPart;
    e.sharpness = cfg.dlaaFsrSharpness;
    unsigned result = 0;
    if (!fsr::Evaluate(c, f.fsr, e, result)) {
        if (g_fsrFailLogs < 8) {
            ++g_fsrFailLogs;
            Log("DLAA: FSR evaluation for %s failed: 0x%08X%s", kViewName[view], result,
                result == fsr::kBehind ? " (the GPU is behind with FSR's work)"
                : fsr::DeviceLost()    ? " (FSR's Direct3D 12 device is lost)"
                                       : "");
        }
        return false;
    }
    c->CopySubresourceRegion(out, 0, 0, 0, 0, t.output, 0, nullptr);
    ++g_fsrEvals;
    return true;
}

// A TAA resolve DLSS did not replace; after kMaxEvalFails in a row the game's TAA for the rest of the session.
void CountFailedEvaluation() {
    if (++g_evalFails < kMaxEvalFails) return;
    Log("DLAA: %d failed evaluations in a row; the game's TAA for the rest of the session", g_evalFails);
    SetState("off: DLSS evaluation keeps failing");
    g_failed = true;
    g_on = false;
}

DXGI_FORMAT ViewFormat(ID3D11ShaderResourceView* v) {
    if (!v) return DXGI_FORMAT_UNKNOWN;
    D3D11_SHADER_RESOURCE_VIEW_DESC d;
    v->GetDesc(&d);
    return d.Format;
}

bool IsTaaResolve(ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* const* srv) {
    if (!rtv || !srv[0] || !srv[1] || !srv[3]) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    rtv->GetDesc(&rd);
    return rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && ViewFormat(srv[2]) == DXGI_FORMAT_R11G11B10_FLOAT &&
           ViewFormat(srv[3]) == DXGI_FORMAT_R16G16_FLOAT && ViewFormat(srv[5]) == DXGI_FORMAT_R8_UNORM;
}

// The game's TAA resolve in a shot frame while the hotkey gives the game's TAA: input and stencil now, the target after
// the draw (FinishTaaShot at the next draw).
void StartTaaShot(ID3D11DeviceContext* c) {
    const int view = g_group.load(std::memory_order_relaxed) + 1;
    if (!ShotWanted(view) || g_pend.target) return;
    ID3D11ShaderResourceView* srv[6] = {};
    c->PSGetShaderResources(0, 6, srv);
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (IsTaaResolve(rtv, srv)) {
        ID3D11Texture2D* color = TexOf(srv[1]);
        ID3D11Texture2D* st = TexOf(srv[4]);
        g_pend.in = StagingCopy(c, color);
        g_pend.stencil = StagingCopy(c, st);
        g_pend.target = TexOf(rtv);
        g_pend.view = view;
        g_shotViews |= 1u << view;
        SafeRelease(color);
        SafeRelease(st);
        if (!g_pend.in || !g_pend.target) ReleasePending();
    }
    for (auto*& v : srv) SafeRelease(v);
    SafeRelease(rtv);
}

void FinishTaaShot(ID3D11DeviceContext* c) {
    ID3D11Texture2D* out = StagingCopy(c, g_pend.target);
    MeasureShot(c, g_pend.view, "game TAA", g_pend.in, g_pend.stencil, out);
    SafeRelease(out);
    ReleasePending();
}

// GPU spans of a quad view's DLSS step (kViewName 1..4; `first`: the kind's outer L entry); stereo has none.
void ViewSpanBegin(gpu::Span first, int view) {
    if (view >= 1) gpu::SpanBegin((gpu::Span)(first + view - 1));
}
void ViewSpanEnd(gpu::Span first, int view) {
    if (view >= 1) gpu::SpanEnd((gpu::Span)(first + view - 1));
}

// A DrawIndexed(6) on the immediate context. The engine records its TAA resolve into a command buffer and replays it
// later, so the draw is recognized by what is bound (docs/ams2-renderer.md): target and history R11G11B10_FLOAT,
// t3 motion vectors R16G16_FLOAT, t5 locks R8_UNORM. Returns kNotTaa, kDone (DLSS ran, skip the draw) or kFailed.
// afterDraw: the game's TAA resolve already ran (cockpit_taa): DLSS runs after it and only the pixels outside the
// player's car (stencil bit 0x200) take the DLSS result.
// countEarly: a failure before DLSS's evaluation (sizes, textures) counts toward kMaxEvalFails too. DLSS SR's scene
// phase needs that: without DLSS the game's TAA there reads the render-size clones and nothing is carried.
int Evaluate(ID3D11DeviceContext* c, bool afterDraw, bool countEarly = false) {
    const int view = g_group.load(std::memory_order_relaxed) + 1;
    ++g_evalSeq;
    ID3D11ShaderResourceView* srv[6] = {};
    c->PSGetShaderResources(0, 6, srv);
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    ID3D11Texture2D* tex[4] = {};  // depth, color, motion vectors, target
    int result = kNotTaa;
    ID3D11Texture2D* stencil = nullptr;  // t4: the game's normal/stencil (bias mask, shot statistics)
    bool spanOpen = false;   // the view's DlssOuterL span
    bool evaluated = false;  // DLSS's evaluation was called (its failure is counted there)
    [&] {
        if (!IsTaaResolve(rtv, srv)) return;
        result = kFailed;  // from here on it is the TAA resolve
        if (g_failed) return;
        ViewSpanBegin(gpu::DlssOuterL, view);
        spanOpen = true;
        if (g_dev && g_gen != gpu::Generation()) {
            Log("DLAA: the device changed; NGX starts again");
            DropNgxLocked();
        }
        if (!g_dev && !InitBackend(c)) {
            g_failed = g_startFailed = true;
            g_on = false;
            DropNgxLocked();
            return;
        }
        const int req = g_upscalerReq.exchange(-1);
        if (req >= 0 && (req == 1) != g_fsr) SwitchUpscaler(req == 1);
        if (!g_params && !g_fsr) return;
        ID3D11View* views[4] = {srv[0], srv[1], srv[3], rtv};
        for (int i = 0; i < 4; ++i) {
            ID3D11Resource* r = nullptr;
            views[i]->GetResource(&r);
            if (!r) return;
            HRESULT hr = r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex[i]);
            r->Release();
            if (FAILED(hr) || !tex[i]) return;
        }
        D3D11_TEXTURE2D_DESC d[4];
        for (int i = 0; i < 4; ++i) tex[i]->GetDesc(&d[i]);
        const DXGI_FORMAT vf[3] = {ViewFormat(srv[0]), ViewFormat(srv[1]), ViewFormat(srv[3])};
        const UINT w = d[3].Width, h = d[3].Height;  // the TAA target: DLSS's output size
        const UINT iw = d[0].Width, ih = d[0].Height;  // its inputs (DLSS SR: the clones at the render size)
        // The target may be a slice of an array (MVR): DLSS's result goes into the slice the game's view writes.
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rtv->GetDesc(&rd);
        const UINT targetSlice =
            rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? rd.Texture2DArray.FirstArraySlice : 0;
        const UINT targetSub = D3D11CalcSubresource(0, targetSlice, d[3].MipLevels);
        if (!g_formatsLogged[view]) {
            g_formatsLogged[view] = true;
            Log("DLAA: TAA resolve found (%s): depth %ux%u fmt %d (view %d), color %ux%u fmt %d (view %d), motion %ux%u fmt "
                "%d (view %d), target %ux%u fmt %d, slice %u of %u",
                kViewName[view], d[0].Width, d[0].Height, (int)d[0].Format, (int)vf[0], d[1].Width, d[1].Height, (int)d[1].Format,
                (int)vf[1], d[2].Width, d[2].Height, (int)d[2].Format, (int)vf[2], w, h, (int)d[3].Format, targetSlice,
                d[3].ArraySize);
        }
        if (targetSlice >= d[3].ArraySize) return;
        bool sizesOk = d[3].SampleDesc.Count == 1 && (g_sr ? iw <= w && ih <= h : iw == w && ih == h);
        for (int i = 0; i < 3; ++i) sizesOk &= d[i].Width == iw && d[i].Height == ih && d[i].SampleDesc.Count == 1;
        if (!sizesOk) {
            if (g_sizeLogs < 8) {
                ++g_sizeLogs;
                Log("DLAA: TAA inputs differ in size or are multisampled (depth %ux%u, color %ux%u, motion %ux%u, target "
                    "%ux%u); the game's TAA for this draw",
                    d[0].Width, d[0].Height, d[1].Width, d[1].Height, d[2].Width, d[2].Height, w, h);
            }
            return;
        }
        // DLSS reads typed 2D resources: a typeless engine texture (or a two-slice array, MVR B17) is copied into a typed
        // single one first.
        ID3D11Resource* in[3] = {};
        for (int i = 0; i < 3; ++i) {
            if (!IsTypeless(d[i].Format) && d[i].ArraySize == 1) {
                in[i] = tex[i];
                continue;
            }
            ID3D11Texture2D* s = ScratchFor(d[i], vf[i], D3D11_BIND_SHADER_RESOURCE);
            if (!s) return;
            // B20 K5b: the slice the game's view reads (focus's slice of the engine's three-slice array; MVR B17's
            // arrays: slice 0), not the array as a whole (a copy of it sees slice 0 without the clones' hooks).
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            static_cast<ID3D11ShaderResourceView*>(views[i])->GetDesc(&sd);
            const UINT slice = sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? sd.Texture2DArray.FirstArraySlice : 0;
            if (d[i].ArraySize == 1)
                c->CopyResource(s, tex[i]);
            else
                for (UINT m = 0; m < d[i].MipLevels; ++m)
                    c->CopySubresourceRegion(s, m, 0, 0, 0, tex[i], D3D11CalcSubresource(m, slice, d[i].MipLevels), nullptr);
            in[i] = s;
        }
        ID3D11Texture2D* out = ScratchFor(d[3], d[3].Format, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        if (!out) return;
        stencil = TexOf(srv[4]);

        // Displays pass after DLSS: the displays from the current frame (DisplaysFor) and those drawn again at the
        // output size (display_redraw.h, focus views).
        const bool dispCurrent = DisplaysFor(view, (double)iw / w);
        ID3D11ShaderResourceView* redrawn[2] = {};
        const bool redraw = view >= 1 && displayredraw::Wanted() && !CockpitTaaNow();
        const bool dispRedrawn = redraw && view >= 3 && displayredraw::Result(view - 3, w, h, redrawn);
        const bool dispOn = dispCurrent || dispRedrawn;
        if (redraw) displayredraw::NoteOutput(view >= 3 ? view - 3 : view + 1, iw, ih, w, h);

        // Bias-current-color mask on the displays (stencil 0x88, MaskValueNow), at the render size like DLSS's color
        // input: with DLSS SR the stencil is the scene's, at the render size (or larger: the corner of its slice).
        const float maskValue = MaskValueNow();
        const uint32_t maskBits = MaskBitsNow();
        ID3D11Texture2D* mask = nullptr;
        ID3D11UnorderedAccessView* maskUav = nullptr;
        ID3D11ShaderResourceView* maskStencil = nullptr;  // ours (StencilViewFor), not referenced
        UINT stencilSlice = 0;
        DXGI_FORMAT stencilFmt = DXGI_FORMAT_UNKNOWN;  // the format the game reads it through
        if (stencil) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            srv[4]->GetDesc(&vd);
            stencilFmt = vd.Format;
            if (vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) stencilSlice = vd.Texture2DArray.FirstArraySlice;
            D3D11_TEXTURE2D_DESC sd;
            stencil->GetDesc(&sd);
            if (!g_maskViewLogged[view]) {
                g_maskViewLogged[view] = true;
                Log("DLAA: %s: the game's normal/stencil %ux%u, %u slice(s), format %d; its view: dimension %d, format "
                    "%d, slice %u (of %u); render size %ux%u",
                    kViewName[view], sd.Width, sd.Height, sd.ArraySize, (int)sd.Format, (int)vd.ViewDimension,
                    (int)vd.Format, stencilSlice,
                    vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? vd.Texture2DArray.ArraySize : 1, iw, ih);
            }
            if ((maskValue > 0 || dispOn) && sd.SampleDesc.Count == 1 && sd.Width >= iw && sd.Height >= ih)
                maskStencil = StencilViewFor(stencil, stencilSlice, vd.Format);
        }
        // Displays pass after DLSS (DisplaysNow): DLSS's result (out, read) into a second texture (dispTex), the
        // displays from the current frame's color (curSrv) at the render size.
        bool dispDone = false;  // the pass ran: dispTex holds the result
        ID3D11Texture2D* dispTex = nullptr;
        ID3D11UnorderedAccessView* dispUav = nullptr;
        ID3D11ShaderResourceView* dispIn[2] = {};  // DLSS's result, the current frame (not referenced)
        if (dispOn && maskStencil && EnsureDisplaysShader()) {
            dispTex = ScratchFor(d[3], d[3].Format, D3D11_BIND_UNORDERED_ACCESS);
            dispUav = dispTex ? UavFor(dispTex) : nullptr;
            dispIn[0] = SrvFor(out);
            if (in[1] != tex[1]) {
                dispIn[1] = SrvFor((ID3D11Texture2D*)in[1]);
            } else {
                D3D11_SHADER_RESOURCE_VIEW_DESC cd{};
                srv[1]->GetDesc(&cd);
                if (cd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) dispIn[1] = srv[1];
            }
            if (!dispUav || !dispIn[0] || !dispIn[1]) dispTex = nullptr;
        }
        if (!g_fsr && maskValue > 0 && maskStencil && EnsureMaskShader()) {
            D3D11_TEXTURE2D_DESC sd;
            stencil->GetDesc(&sd);
            if (sd.Width >= iw && sd.Height >= ih && sd.SampleDesc.Count == 1) {
                D3D11_TEXTURE2D_DESC md = d[3];
                md.Width = iw;
                md.Height = ih;
                md.MipLevels = 1;
                mask = ScratchFor(md, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
                maskUav = mask ? UavFor(mask) : nullptr;
            } else if (!g_maskSizeLogged) {
                g_maskSizeLogged = true;
                Log("DLAA: no bias mask for %s: the stencil is %ux%u (%u samples), the render size %ux%u",
                    kViewName[view], sd.Width, sd.Height, sd.SampleDesc.Count, iw, ih);
            }
            if (!maskUav) {
                mask = nullptr;
            } else if (maskValue != g_maskCbValue || maskBits != g_maskCbBits) {
                float v[4] = {maskValue, 0, 0, 0};
                memcpy(&v[1], &maskBits, sizeof(maskBits));
                c->UpdateSubresource(g_maskCb, 0, nullptr, v, 0, 0);
                g_maskCbValue = maskValue;
                g_maskCbBits = maskBits;
                Log("DLAA: bias mask %.2f on stencil class 0x%02X (%s)", maskValue, maskBits, MaskBitsText(maskBits));
            }
        }
        // Cockpit from the game's TAA: its result (now in the target) is copied aside before DLSS overwrites anything.
        ID3D11ShaderResourceView* taaSrv = nullptr;
        ID3D11UnorderedAccessView* outUav = nullptr;
        ID3D11ShaderResourceView* cockpitStencil = nullptr;  // ours (StencilViewFor), not referenced
        if (afterDraw) {
            D3D11_TEXTURE2D_DESC sd{};
            if (stencil) stencil->GetDesc(&sd);
            ID3D11Texture2D* taaCopy = ScratchFor(d[3], d[3].Format, D3D11_BIND_SHADER_RESOURCE);
            if (!stencil || sd.Width != w || sd.Height != h || sd.SampleDesc.Count != 1 || !taaCopy ||
                !EnsureCockpitShader())
                return;
            taaSrv = SrvFor(taaCopy);
            outUav = UavFor(out);
            cockpitStencil = StencilViewFor(stencil, stencilSlice, stencilFmt);
            if (!taaSrv || !outUav || !cockpitStencil) return;  // the game's TAA result stays everywhere
            if (d[3].ArraySize == 1)
                c->CopyResource(taaCopy, tex[3]);
            else
                c->CopySubresourceRegion(taaCopy, 0, 0, 0, 0, tex[3], targetSub, nullptr);
            // Stencil high byte: 0x88 displays and mirrors, 0x86 the rest of the player's car (both 0x80). Testing any
            // single bit took more: 0x08 is also in the trees (0x1A) and the sky (0x28), whose soft leaf edges then came
            // from the game's TAA and thinned out while the head moved (docs/dlaa-trees.md).
            const uint32_t bits = CockpitTaaNow() >= 2 ? 0x80 : 0x88;
            if (bits != g_cockpitCbBits) {
                const uint32_t v[4] = {bits, 0, 0, 0};
                c->UpdateSubresource(g_cockpitCb, 0, nullptr, v, 0, 0);
                g_cockpitCbBits = bits;
            }
        }

        // The projection offset the render tasks set in this frame (SetJitter hook). The engine clears the device
        // slots again before the TAA replay (test 2), so the device array is only a fallback.
        float j[2] = {0, 0};
        void* dev = nullptr;
        uint32_t counter = 0;
        const uint32_t ctx = g_lastCtx.load();
        if (g_devGlobal && hooks::TryRead(g_devGlobal, &dev, sizeof(dev)) && dev) {
            hooks::TryRead((const uint8_t*)dev + kFrameCounterOffset, &counter, sizeof(counter));
            if (g_jitCounter == counter) {
                j[0] = g_jit[0];
                j[1] = g_jit[1];
            } else if (ctx < kMaxCtx) {
                hooks::TryRead((const uint8_t*)dev + hooks::Value(Id::JitterOffset) + ctx * 8, j, sizeof(j));
            }
        }
        if (g_diagLogs < 12 && dev) {
            ++g_diagLogs;
            Log("DLAA: evaluation %d: motion vectors %p, frame counter %u, jitter used (%.4f, %.4f); last non-zero "
                "SetJitter (%.4f, %.4f) context %u at frame counter %u; SetJitter calls %llu (non-zero %llu)",
                g_diagLogs, (void*)tex[2], counter, j[0], j[1], g_jit[0], g_jit[1], g_jitCtx, g_jitCounter,
                (unsigned long long)g_setCalls, (unsigned long long)g_setNonzero);
        }

        const uint64_t frame = g_frame.load();
        ID3DDeviceContextState* prev = nullptr;
        g_ctx1->SwapDeviceContextState(g_ctxState, &prev);
        t_inside = true;
        NVSDK_NGX_Result r = NVSDK_NGX_Result_Fail;
        Feature* f = nullptr;
        evaluated = true;
        Protect("evaluate", [&] {
            f = FeatureFor(c, view, (uintptr_t)tex[2], iw, ih, w, h, vf[1], rd.Format);
            if (!f) return;
            // MVR (mvr_motion.h): outer's motion vectors kept per eye, the focus views' made from them.
            ID3D11Resource* mv = in[2];
            if (view >= 1) {
                ViewSpanBegin(gpu::DlssMvOuterL, view);
                const int eye = (view - 1) & 1;
                const bool shot = g_shot.load(std::memory_order_relaxed);
                if (view <= 2)
                    mvrmotion::StoreOuter(c, eye, (ID3D11Texture2D*)in[2], (ID3D11Texture2D*)in[0], frame, shot);
                else if (ID3D11Texture2D* m = mvrmotion::ForFocus(c, eye, (ID3D11Texture2D*)in[0],
                                                                  (ID3D11Texture2D*)in[2], iw, ih, frame, shot))
                    mv = m;
                ViewSpanEnd(gpu::DlssMvOuterL, view);
            }
            fgsource::OnDlaaView(c, view - 1, mv, in[0], in[1], iw, ih);
            if (mask) {
                c->CSSetShader(g_maskCs, nullptr, 0);
                c->CSSetConstantBuffers(0, 1, &g_maskCb);
                c->CSSetShaderResources(2, 1, &maskStencil);
                c->CSSetUnorderedAccessViews(0, 1, &maskUav, nullptr);
                c->Dispatch((iw + 7) / 8, (ih + 7) / 8, 1);
                ID3D11ShaderResourceView* noSrv = nullptr;
                ID3D11UnorderedAccessView* noUav = nullptr;
                c->CSSetShaderResources(2, 1, &noSrv);
                c->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
                c->CSSetShader(nullptr, nullptr, 0);
                ++g_maskEvals;
            }
            NVSDK_NGX_D3D11_DLSS_Eval_Params e{};
            e.Feature.pInColor = in[1];
            e.Feature.pInOutput = out;
            e.pInDepth = in[0];
            e.pInMotionVectors = mv;
            e.InJitterOffsetX = j[0] * Cfg().dlaaJitterScaleX;
            e.InJitterOffsetY = j[1] * Cfg().dlaaJitterScaleY;
            e.InRenderSubrectDimensions.Width = iw;
            e.InRenderSubrectDimensions.Height = ih;
            e.InReset = (f->fresh || frame > f->lastFrame + 2) ? 1 : 0;
            // The engine stores uv now - uv before; DLSS wants the offset to the previous position in pixels.
            e.InMVScaleX = -(float)iw;
            e.InMVScaleY = -(float)ih;
            e.InPreExposure = 1.0f;
            e.InExposureScale = Cfg().dlaaExposureScale;
            e.pInBiasCurrentColorMask = mask;
            ViewSpanBegin(gpu::DlssEvalOuterL, view);
            if (!g_fsr) {
                r = NGX_D3D11_EVALUATE_DLSS_EXT(c, f->handle, g_params, &e);
            } else {
                // The depth as an SRV: ours on a typed copy, else the game's own single-texture view.
                ID3D11ShaderResourceView* depthSrv = nullptr;
                if (in[0] != tex[0]) {
                    depthSrv = SrvFor((ID3D11Texture2D*)in[0]);
                } else {
                    D3D11_SHADER_RESOURCE_VIEW_DESC dd{};
                    srv[0]->GetDesc(&dd);
                    if (dd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) depthSrv = srv[0];
                }
                r = depthSrv && EvaluateFsr(c, *f, view, in[1], depthSrv, mv, out, iw, ih, e.InJitterOffsetX,
                                            e.InJitterOffsetY, e.InReset != 0)
                        ? NVSDK_NGX_Result_Success
                        : NVSDK_NGX_Result_Fail;
            }
            ViewSpanEnd(gpu::DlssEvalOuterL, view);
            if (afterDraw && NVSDK_NGX_SUCCEED(r)) {
                ID3D11ShaderResourceView* in2[2] = {cockpitStencil, taaSrv};
                c->CSSetShader(g_cockpitCs, nullptr, 0);
                c->CSSetConstantBuffers(1, 1, &g_cockpitCb);
                c->CSSetShaderResources(0, 2, in2);
                c->CSSetUnorderedAccessViews(0, 1, &outUav, nullptr);
                c->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
                ID3D11ShaderResourceView* noSrv[2] = {};
                ID3D11UnorderedAccessView* noUav = nullptr;
                c->CSSetShaderResources(0, 2, noSrv);
                c->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
                c->CSSetShader(nullptr, nullptr, 0);
                ++g_cockpitEvals;
            }
            // NR prototype (nr.h, [nr] mode=focus): the focus views' DLAA result through the D3D12 bridge, still in
            // DLAA's own context state.
            if (NVSDK_NGX_SUCCEED(r) && nr::Wanted(view))
                nr::Process(c, view, SrvFor(out), UavFor(out), mv, in[0], w, h, iw, ih, e.InReset != 0);
            // Displays pass (S2.4): the result goes to dispTex, which then replaces out as the copy into the target.
            if (NVSDK_NGX_SUCCEED(r) && dispTex) {
                ViewSpanBegin(gpu::DlssDispOuterL, view);
                // The engine moves the projection by the offset DLSS gets, so the image moves by as much: the scene
                // point of a render position lies at that position plus the jitter.
                const float jx = e.InJitterOffsetX, jy = e.InJitterOffsetY;
                struct {
                    uint32_t bits, edge;
                    float shift[2], toRender[2];
                    uint32_t renderSize[2];
                    float stencilShift[2];
                    uint32_t current, redrawn;
                } cb{MaskBitsNow(), (uint32_t)Cfg().dlaaDisplayEdge, {jx, jy},
                     {(float)iw / (float)w, (float)ih / (float)h}, {iw, ih}, {jx, jy},
                     dispCurrent ? 1u : 0u, dispRedrawn ? 1u : 0u};
                static_assert(sizeof(cb) == 48, "DisplayParams in shaders/dlaa.hlsl");
                if (dispRedrawn) c->CSSetShaderResources(5, 2, redrawn);
                c->UpdateSubresource(g_dispCb, 0, nullptr, &cb, 0, 0);
                c->CSSetShader(g_dispCs, nullptr, 0);
                c->CSSetConstantBuffers(2, 1, &g_dispCb);
                c->CSSetShaderResources(2, 1, &maskStencil);
                c->CSSetShaderResources(3, 2, dispIn);
                c->CSSetUnorderedAccessViews(1, 1, &dispUav, nullptr);
                c->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
                ID3D11ShaderResourceView* noSrv[5] = {};
                ID3D11UnorderedAccessView* noUav = nullptr;
                c->CSSetShaderResources(2, 5, noSrv);
                c->CSSetUnorderedAccessViews(1, 1, &noUav, nullptr);
                c->CSSetShader(nullptr, nullptr, 0);
                ++g_dispEvals;
                dispDone = true;
                ViewSpanEnd(gpu::DlssDispOuterL, view);
            }
        });
        t_inside = false;
        g_ctx1->SwapDeviceContextState(prev, nullptr);
        SafeRelease(prev);
        if (!f || NVSDK_NGX_FAILED(r)) {
            if (f && !g_fsr && g_evalFails < 5) Log("DLAA: DLSS evaluate failed: %s", ResultText(r).c_str());
            CountFailedEvaluation();
            return;
        }
        if (g_evalFails || !g_viewLogged[view]) {
            g_viewLogged[view] = true;
            Log("DLAA: %s replaces the game's TAA resolve (%s, %ux%u -> %ux%u)", Upscaler(), kViewName[view], iw, ih, w, h);
            SetRunningState(view != 0);
        }
        g_viewEvals[view].fetch_add(1, std::memory_order_relaxed);
        g_evalFails = 0;
        f->fresh = false;
        f->lastFrame = frame;
        if (ShotWanted(view)) {
            g_shotViews |= 1u << view;
            ID3D11Texture2D* sIn = StagingCopy(c, (ID3D11Texture2D*)in[1]);
            ID3D11Texture2D* sSt = StagingCopy(c, stencil);
            ID3D11Texture2D* sOut = StagingCopy(c, out);
            char mode[224];
            snprintf(mode, sizeof(mode), "%s, game's TAA for %s, %s, bias mask %.2f, displays pass: %s, edge %d px",
                     g_fsr ? (iw != w ? "FSR upscaling" : "FSR native AA") : iw != w ? "DLSS SR" : "DLAA", CockpitText(afterDraw ? CockpitTaaNow() : 0), ExposureText().c_str(),
                     mask ? maskValue : 0.0f, dispDone ? "on" : "off", Cfg().dlaaDisplayEdge);
            MeasureShot(c, view, mode, sIn, sSt, sOut);
            SafeRelease(sIn);
            SafeRelease(sSt);
            SafeRelease(sOut);
            if (g_sr && view >= 1)
                MeasureDisplays(c, view, stencil, stencilSlice, iw, ih, MaskBitsNow(), dispDone);
        }
        if (d[3].ArraySize == 1)
            c->CopyResource(tex[3], dispDone ? dispTex : out);
        else
            c->CopySubresourceRegion(tex[3], targetSub, 0, 0, 0, dispDone ? dispTex : out, 0, nullptr);
        ViewSpanEnd(gpu::DlssOuterL, view);
        spanOpen = false;
        if (g_sr) sr::ShotDlss(c, tex[1], tex[3]);  // shot frame only
        result = kDone;
    }();
    if (spanOpen) ViewSpanEnd(gpu::DlssOuterL, view);
    if (countEarly && result == kFailed && !evaluated && !g_failed) CountFailedEvaluation();
    for (auto*& t : tex) SafeRelease(t);
    SafeRelease(stencil);
    for (auto*& v : srv) SafeRelease(v);
    SafeRelease(rtv);
    return result;
}

// NGX was tried on this device and gives no DLSS.
bool NgxRefused() { return g_ngxTried && !g_params; }
// DLSS or FSR is started: one of them computes the views (or the hotkey has the game's TAA).
bool BackendRuns() { return g_params || g_fsr; }

#else
bool NgxRefused() { return false; }
bool BackendRuns() { return false; }
#endif  // QVFR_HAVE_DLSS

bool Wanted() { return g_on.load() && g_active.load() && !g_failed; }

#ifdef QVFR_HAVE_DLSS
bool BoundIsTaa(ID3D11DeviceContext* c) {
    ID3D11ShaderResourceView* srv[6] = {};
    c->PSGetShaderResources(0, 6, srv);
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    const bool taa = IsTaaResolve(rtv, srv);
    for (auto*& v : srv) SafeRelease(v);
    SafeRelease(rtv);
    return taa;
}
#endif

// A DrawIndexed on some context: true = DLSS replaced the game's TAA resolve (the draw is not forwarded).
bool Replace(ID3D11DeviceContext* c, UINT n) {
    if (t_inside || c != gpu::Context()) return false;
#ifdef QVFR_HAVE_DLSS
    if (g_pend.target) Protect("shot", [&] { FinishTaaShot(c); });  // the last draw was the game's TAA resolve
    if (n == 6 && !g_failed && g_on.load() && !g_active.load() && g_shot.load(std::memory_order_relaxed))
        Protect("shot", [&] { StartTaaShot(c); });
#endif
    if (n != 6) return false;
    if (!Wanted()) {
#ifdef QVFR_HAVE_DLSS
        // DLSS stopped earlier in this frame: a group already in its scene set still ends the scene phase at its TAA
        // draw, so the game's TAA and the passes after it get the textures of the view size. Clones learning while the
        // game's TAA runs (the hotkey) learn the scene phase's end at that draw too; without it every texture written
        // after TAA joins the scene set, and once DLSS runs again outer L draws its eye's image into a render-size clone.
        if (g_sr) {
            bool taa = false;
            Protect("draw", [&] { taa = BoundIsTaa(c); });
            if (taa && clones::SceneIn()) {
                clones::SceneEnd(c);
                g_fallbacks.fetch_add(1, std::memory_order_relaxed);
            } else if (taa) {
                clones::MarkTaa(c);
            }
        }
#endif
        return false;
    }
    int r = kNotTaa;
#ifdef QVFR_HAVE_DLSS
    // DLSS SR (sr.h): with the clones in, DLSS scales the scene to the eye size, the textures the passes after TAA need
    // are carried into the originals and the scene phase ends; the game's draw is skipped. Without them (learning, off)
    // the draw ends the learning groups' scene phase and DLSS runs as DLAA at the eye size.
    if (g_sr) {
        bool taa = false;
        Protect("draw", [&] { taa = BoundIsTaa(c); });
        if (!taa) return false;
        if (clones::SceneIn()) {
            {
                clones::RawScope raw;  // our calls pass the clones' hooks as they are
                Protect("draw", [&] { r = Evaluate(c, false, true); });
                if (r == kDone)
                    Protect("carry", [&] {
                        const int view = g_group.load(std::memory_order_relaxed) + 1;
                        ViewSpanBegin(gpu::CarryOuterL, view);
                        Carry(c);
                        ViewSpanEnd(gpu::CarryOuterL, view);
                    });
            }
            clones::SceneEnd(c);
            samplers::SceneEnd(c);
            if (r == kDone) {
                g_evals.fetch_add(1, std::memory_order_relaxed);
                g_srEvals.fetch_add(1, std::memory_order_relaxed);
                g_lastOkFrame = g_frame.load();
                return true;
            }
            g_fallbacks.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Learning keeps DLAA at the eye size, not the game's TAA: with the game's draw in the learning groups the
        // clones learned fewer carried textures (5-7 instead of 10-12) and the windscreen flickered (2026-11-17).
        // Its DLSS features go once the scene sets' ones run (kFeatureIdleFrames).
        clones::MarkTaa(c);
    }
    if (CockpitTaaNow()) {
        // The game's TAA draw goes on; DLSS and the cockpit composition run in After.
        Protect("draw", [&] {
            ID3D11ShaderResourceView* srv[6] = {};
            c->PSGetShaderResources(0, 6, srv);
            ID3D11RenderTargetView* rtv = nullptr;
            c->OMGetRenderTargets(1, &rtv, nullptr);
            t_after = IsTaaResolve(rtv, srv);
            for (auto*& v : srv) SafeRelease(v);
            SafeRelease(rtv);
        });
        if (t_after) samplers::SceneEnd(c);
        return false;
    }
    Protect("draw", [&] { r = Evaluate(c, false); });
    if (r != kNotTaa) samplers::SceneEnd(c);
#endif
    if (r == kDone) {
        g_evals.fetch_add(1, std::memory_order_relaxed);
        g_lastOkFrame = g_frame.load();
        return true;
    }
    if (r == kFailed) g_fallbacks.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// After a forwarded DrawIndexed: the game's TAA resolve ran (cockpit_taa), DLSS for the rest of the image.
void After(ID3D11DeviceContext* c) {
    if (!t_after) return;
    t_after = false;
#ifdef QVFR_HAVE_DLSS
    int r = kNotTaa;
    Protect("after", [&] { r = Evaluate(c, true); });
    if (r == kDone) {
        g_evals.fetch_add(1, std::memory_order_relaxed);
        g_lastOkFrame = g_frame.load();
    } else if (r == kFailed) {
        g_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
#endif
}

void STDMETHODCALLTYPE D_DrawIndexed(ID3D11DeviceContext* c, UINT n, UINT start, INT base) {
    hookprof::Scope prof(hookprof::KDraw);
    if (n <= 6 && farplane::Wanted() && c == gpu::Context()) farplane::OnDraw(c);
    srcb::OnDraw(c);  // stereo DLSS SR: after the TAA resolve, the constants at the view size
    if (Replace(c, n)) return;
    {
        hookprof::Orig o;
        o_drawIndexed(c, n, start, base);
    }
    After(c);
}

bool Inside() { return t_inside; }

void EnsureD3DHooks() {
    if (g_d3dHooked.load()) return;
    ID3D11DeviceContext* imm = gpu::Context();
    if (!imm) return;  // before the first Submit: the game's TAA
    if (g_d3dHooked.exchange(true)) return;  // another thread installs them
    // Quad mode: sun_fx owns the DrawIndexed hook (a second hook on the same function would fail).
    if (Cfg().quadMode == QuadMode::Quad && sunfx::SetDrawReplace(Replace, Inside, After)) {
        g_external = true;
        Log("DLAA: the TAA resolve draws come through the quad module's DrawIndexed hook (immediate context %p)",
            (void*)imm);
        return;
    }
    Protect("D3D11 hooks", [&] {
        bool ok = ctxhooks::Create(imm, 12, (void*)D_DrawIndexed, (void**)&o_drawIndexed, "DrawIndexed");
        Log("DLAA: D3D11 DrawIndexed hook %s on immediate context %p", ok ? "installed" : "FAILED", (void*)imm);
        if (!ok) {
            g_failed = true;
            g_on = false;
            SetState("off: D3D11 draw hook failed");
        }
    });
}

// Records the TAA resolve into the engine's command buffer: the render context gives the jitter at replay time.
void __fastcall D_Resolve(void* taa, void* src, void* normal, uint32_t ctx, void* camera, uint64_t a6, int view) {
    if (g_resolves.fetch_add(1, std::memory_order_relaxed) == 0) diag::Set("Game TAA", diag::kGameTaaOn);
    g_lastCtx = ctx;
    fgsource::NoteCamera(camera, view);
    if (Wanted()) EnsureD3DHooks();
    char ev[128] = "";
    if (mvrpass::TaskMapFrame()) {  // S1 probe: only in a task map frame (no cost otherwise)
        snprintf(ev, sizeof(ev), "TAA resolve recording begins (view slot %d, render context %u, from AMS2AVX.exe+0x%llX)",
                 view, ctx, (unsigned long long)((uintptr_t)_ReturnAddress() - hooks::ExeBase()));
        mvrpass::TaskMapEvent(ev);
    }
    o_resolve(taa, src, normal, ctx, camera, a6, view);
    if (ev[0]) mvrpass::TaskMapEvent("TAA resolve recording ends");
}

// The locks pass only feeds the game's TAA: not recorded while DLSS replaced the last frames' resolves.
void __fastcall D_SetJitter(void* dev, const float* offset, uint32_t ctx) {
    o_setJitter(dev, offset, ctx);
    void* ret = _ReturnAddress();
    Protect("SetJitter", [&] {
        float v[2] = {0, 0};
        if (!hooks::TryRead(offset, v, sizeof(v))) return;
        uint32_t counter = 0;
        hooks::TryRead((const uint8_t*)dev + kFrameCounterOffset, &counter, sizeof(counter));
        ++g_setCalls;
        if (v[0] != 0.0f || v[1] != 0.0f) {
            ++g_setNonzero;
            g_jit[0] = v[0];
            g_jit[1] = v[1];
            g_jitCounter = counter;
            g_jitCtx = ctx;
        }
        const bool trace = g_traceLeft.load(std::memory_order_relaxed) > 0 && g_traceLeft.fetch_sub(1) > 0;
        if (g_setLogs < 8 || trace) {  // one frame's worth: which tasks set and clear the offset
            ++g_setLogs;
            Log("DLAA: SetJitter #%d: context %u, (%.4f, %.4f), frame counter %u, from AMS2AVX.exe+0x%llX", g_setLogs, ctx,
                v[0], v[1], counter, (unsigned long long)((uintptr_t)ret - hooks::ExeBase()));
        }
    });
}

// The jitter mode and phases of an engine frame (low 32 bits of a latch). The first call of a newer frame latches
// g_jitterNow; an older frame that is no longer latched takes g_jitterNow too.
uint32_t JitterFor(uint32_t frame) {
    for (;;) {
        uint64_t cur = g_jitterLatch.load();
        if ((cur & kLatchValid) && (uint32_t)(cur >> 32) == frame) return (uint32_t)cur;
        const uint64_t prev = g_jitterPrevLatch.load();
        if ((prev & kLatchValid) && (uint32_t)(prev >> 32) == frame) return (uint32_t)prev;
        const uint32_t now = g_jitterNow.load() | kLatchValid;
        if ((cur & kLatchValid) && (int32_t)(frame - (uint32_t)(cur >> 32)) < 0) return now;
        const uint64_t next = ((uint64_t)frame << 32) | now;
        if (g_jitterLatch.compare_exchange_weak(cur, next)) {
            if (cur & kLatchValid) g_jitterPrevLatch.store(cur);
            return now;
        }
    }
}

float* __fastcall D_GetJitter(void* dev, float* out, uint32_t frame) {
    float* r = o_getJitter(dev, out, frame);
    if (!r || (r[0] == 0.0f && r[1] == 0.0f)) return r;  // no TAA object: the engine's (0, 0)
    const uint32_t j = JitterFor(frame);
    const int mode = (int)(j & 0xFF);
    if (mode != jitter::kGame) {
        jitter::Apply(mode, (int)((j >> 8) & 0xFFFF), frame, r);
        g_jitterReplaced.fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

int JitterModeWanted() {
    const int s = g_jitterSwitch.load();
    return s >= 0 ? s : Cfg().dlaaJitter;
}

// The smallest render scale of the views DLSS computes (1 without SR): it sets NVIDIA's phase count, one sequence
// for all views (MVR's view 1 takes outer's jitter with a single correction).
float JitterScaleNow() {
    if (!g_sr) return 1.0f;
    const Config& c = Cfg();
    const bool quad = c.quadMode == QuadMode::Quad;
    const float focus = g_scaleNow[0] >= 0 ? g_scaleNow[0] : quad ? c.dlaaFocusRenderScale : c.dlaaRenderScale;
    if (!quad) return focus;
    return std::min(focus, g_scaleNow[1] >= 0 ? g_scaleNow[1] : c.dlaaOuterRenderScale);
}

std::string JitterText(uint32_t j) {
    const int mode = (int)(j & 0xFF), phases = (int)((j >> 8) & 0xFFFF);
    char buf[160];
    if (mode == jitter::kFull8)
        snprintf(buf, sizeof(buf), "the game's %d phases scaled to the full range (up to +-0.42 px)",
                 jitter::kGamePhases);
    else if (mode == jitter::kNvidia)
        snprintf(buf, sizeof(buf), "full range (up to +-0.50 px), %d phases of Halton (2, 3) for render scale %.2f",
                 phases, JitterScaleNow());
    else
        snprintf(buf, sizeof(buf), "the game's (up to +-0.25 px, %d phases)", jitter::kGamePhases);
    return buf;
}

// Render thread, frame start: what the next engine frames take. Another sequence only while DLSS replaces the TAA.
void UpdateJitterNow() {
    if (!g_getJitterHooked) return;
    const int want = std::clamp(JitterModeWanted(), 0, jitter::kModeCount - 1);
    const int mode = Wanted() ? want : jitter::kGame;
    const int phases = mode == jitter::kNvidia ? jitter::NvidiaPhases(JitterScaleNow()) : jitter::kGamePhases;
    const uint32_t now = (uint32_t)mode | ((uint32_t)phases << 8);
    g_jitterNow = now;
    if (now == g_jitterLogged) return;
    g_jitterLogged = now;
    Log("DLAA: jitter: %s%s", JitterText(now).c_str(),
        mode != want ? " (DLSS is off now; [dlaa] jitter applies while DLSS runs)" : "");
}

bool FrameJitterRead(float out[2]) {
    void* dev = nullptr;
    uint32_t counter = 0;
    if (!g_devGlobal || !hooks::TryRead(g_devGlobal, &dev, sizeof(dev)) || !dev ||
        !hooks::TryRead((const uint8_t*)dev + kFrameCounterOffset, &counter, sizeof(counter)) || counter != g_jitCounter)
        return false;
    out[0] = g_jit[0];
    out[1] = g_jit[1];
    return true;
}

void __fastcall D_Locks(void* taa, void* src, void* normal, uint32_t ctx, void* camera, uint64_t a6, int view) {
    if (Wanted() && Cfg().dlaaSkipLocks && !CockpitTaaNow() && g_evals.load() &&
        g_frame.load() <= g_lastOkFrame.load() + 1) {
        g_locksSkipped.fetch_add(1, std::memory_order_relaxed);
        mvrpass::TaskMapEvent("TAA locks recording skipped (DLSS)");  // S1 probe: one flag load outside a map frame
        return;
    }
    const bool s1 = mvrpass::TaskMapFrame();  // S1 probe
    if (s1) mvrpass::TaskMapEvent("TAA locks recording begins");
    o_locks(taa, src, normal, ctx, camera, a6, view);
    if (s1) mvrpass::TaskMapEvent("TAA locks recording ends");
}

}  // namespace

void Install() {
    if (!Cfg().dlaa) return;
    if (!hooks::Init()) return;
    static bool first = true;
    if (!first) {
        if (g_installed && !g_failed) {
            hooks::EnableAll();
            g_on = true;
        }
        return;
    }
    first = false;
#ifndef QVFR_HAVE_DLSS
    Log("DLAA: this proxy was built without the NVIDIA DLSS SDK; the game's TAA stays");
    SetState("off: this build has no DLSS");
    return;
#else
    if (Cfg().quadMode == QuadMode::Probe) {
        Log("DLAA: off with [quad] mode=probe (both hook the D3D11 draws)");
        SetState("off with [quad] mode=probe");
        return;
    }
    g_sr = Cfg().dlaaSr && (Cfg().quadMode == QuadMode::Off || Cfg().quadMode == QuadMode::Quad);
    if (Cfg().quadMode == QuadMode::Quad && !Cfg().taaViews)
        Log("DLAA: [debug] taa_views=0: the focus views share outer R's TAA targets and get motion vectors without the "
            "focus window's motion (smearing in the focus area)");
    // In quad mode DLAA runs on the quad views, so it needs them as well.
    const Module need = !hooks::Ready(Module::Taa) || Cfg().quadMode != QuadMode::Quad ? Module::Taa : Module::Core;
    if (!hooks::Ready(need)) {
        Log("DLAA: off on this game build (%s%s; see the Resolve lines); the game's TAA stays",
            need == Module::Core ? "quad views off: " : "", hooks::Lacks(need).c_str());
        SetState("off: not available on this game build");
        return;
    }
    std::error_code ec;
    const fs::path dir = RuntimeDir();
    const bool haveDlss = g_haveDlss = fs::exists(dir / L"nvngx_dlss.dll", ec);
    const auto fsrIn = [&](const fs::path& d) {
        return !d.empty() && fs::exists(d / L"amd_fidelityfx_upscaler_dx12.dll", ec) &&
               fs::exists(d / L"amd_fidelityfx_loader_dx12.dll", ec);
    };
    const bool haveFsr = fsr::Built() && (fsrIn(dir) || fsrIn(FsrSpareDir()));
    g_haveFsr = haveFsr;
    if (Cfg().dlaaUpscaler == 1 && !fsr::Built()) {
        Log("DLAA: [dlaa] upscaler=fsr, but this proxy was built without the AMD FSR SDK; the game's TAA stays");
        SetState("off: this build has no FSR");
        return;
    }
    const std::string dirName = RuntimeDirName();
    if (Cfg().dlaaUpscaler == 1 && !haveFsr) {
        diag::Report(diag::Level::Warning, "dlaa-dll",
                     "[dlaa] upscaler=fsr needs %s\\amd_fidelityfx_upscaler_dx12.dll and "
                     "amd_fidelityfx_loader_dx12.dll (AMD FSR); they are missing, so the game's TAA stays.",
                     dirName.c_str());
        SetState("off: " + dirName + "\\amd_fidelityfx_upscaler_dx12.dll missing");
        return;
    }
    if (Cfg().dlaaUpscaler == 0 && !haveDlss) {
        diag::Report(diag::Level::Warning, "dlaa-dll",
                     "[dlaa] mode=dlaa needs %s\\nvngx_dlss.dll (NVIDIA DLSS); it is missing, so the game's TAA "
                     "stays.",
                     dirName.c_str());
        SetState("off: " + dirName + "\\nvngx_dlss.dll missing");
        return;
    }
    Protect("Install", [&] {
        g_devGlobal = (void**)hooks::Address(Id::EngineDevice);
        bool ok = hooks::Create(Id::TaaResolve, (void*)D_Resolve, (void**)&o_resolve);
        ok &= hooks::Create(Id::TaaLocks, (void*)D_Locks, (void**)&o_locks);
        ok &= hooks::Create(Id::SetJitter, (void*)D_SetJitter, (void**)&o_setJitter);
        // Optional: without it the game's jitter stays and DLSS still runs.
        g_getJitterHooked = ok && hooks::Create(Id::GetJitter, (void*)D_GetJitter, (void**)&o_getJitter);
        if (ok && !g_getJitterHooked) Log("DLAA: GetJitter hook failed; the game's jitter stays ([dlaa] jitter ignored)");
        g_installed = ok;
        g_on = ok;
        Log("DLAA: engine hooks %s (CTAAControl resolve and locks; device pointer at AMS2AVX.exe+0x%llX)",
            ok ? "installed" : "INCOMPLETE; the game's TAA stays",
            (unsigned long long)((uintptr_t)g_devGlobal - hooks::ExeBase()));
        SetState(ok ? "on (waiting for the first TAA frame)" : "off: engine hooks failed");
    });
    g_active = true;
#endif
}

void InstallCapture() {
    if (g_installed || g_capture || !hooks::Init()) return;
    if (!hooks::Ready(Module::Taa)) {
        Log("DLAA: no jitter and camera for the frame generation inputs on this game build (%s)",
            hooks::Lacks(Module::Taa).c_str());
        return;
    }
    Protect("InstallCapture", [&] {
        g_devGlobal = (void**)hooks::Address(Id::EngineDevice);
        g_capture = hooks::Create(Id::TaaResolve, (void*)D_Resolve, (void**)&o_resolve) &&
                    hooks::Create(Id::SetJitter, (void*)D_SetJitter, (void**)&o_setJitter);
        Log("DLAA: off; the engine hooks for the frame generation inputs %s", g_capture ? "installed" : "FAILED");
    });
}

void OnFrameStart() {
    if (!g_installed) return;
    g_frame.fetch_add(1);
    Protect("frame", [&] {
        const Config& c = Cfg();
        if (Pressed(c.dlaaKeyMod, c.dlaaKey, g_keyDown)) {
            // With FSR in the build: DLSS -> FSR -> the game's TAA -> DLSS (DLSS unavailable: FSR <-> the game's TAA).
            if (g_active.load() && !g_fsr && fsr::Built()) {
                g_upscalerReq = 1;
                Log("DLAA: hotkey: FSR");
            } else {
                const bool on = !g_active.load();
                g_active = on;
                if (on && fsr::Built()) g_upscalerReq = 0;
                Log("DLAA: hotkey: %s", on ? (fsr::Built() ? "DLSS (FSR where DLSS is not available)" : "DLAA")
                                           : "the game's TAA");
#ifdef QVFR_HAVE_DLSS
                if (on) ResetAllLocked();
#endif
            }
        }
        // [dlaa] upscaler changed in the ini while the game runs.
        if (g_vendor && g_cfgUpscaler != c.dlaaUpscaler) {
            g_cfgUpscaler = c.dlaaUpscaler;
            SetUpscalerSwitch(c.dlaaUpscaler);
        }
        // The upscaler of the start is not available here (DLSS without an RTX card) and another one is chosen now.
        if (g_startFailed && g_upscalerReq.load() >= 0) {
            g_startFailed = g_failed = false;
            g_on = true;
            Log("DLAA: starting again with %s", g_upscalerReq.load() == 1 ? "FSR" : "DLSS");
        }
        const int req = g_gameTaaReq.exchange(-1);
        if (req >= 0 && (req == 0) != g_active.load()) {
            const bool on = req == 0;
            g_active = on;
            Log("DLAA: sequence switch: %s", on ? "DLAA" : "the game's TAA");
#ifdef QVFR_HAVE_DLSS
            if (on) ResetAllLocked();
#endif
        }
#ifdef QVFR_HAVE_DLSS
        CollectFsr();
        // Also when FSR takes over in this frame: its first evaluation comes after the pass with the far plane.
        farplane::Request(farplane::kFsr,
                          Wanted() && (g_fsr || g_upscalerReq.load() == 1 || (!g_dev && c.dlaaUpscaler == 1)));
#endif
        UpdateJitterNow();
        // The game's TAA, from what it does: graphicsconfigopenvrdx11.xml can be stale or written by another build.
        // Only while DLSS is wanted: an entry may keep the hooks with the game's TAA (or MSAA) switched in.
        if (!g_taaChecked && Wanted() && g_resolves.load(std::memory_order_relaxed) == 0 && *quad::RunSuffix()) {
            const double now = NowMs();
            if (g_trackStartMs < 0) {
                g_trackStartMs = now;
            } else if (now - g_trackStartMs >= kNoTaaMs) {
                g_taaChecked = true;
                diag::Set("Game TAA", diag::kGameTaaOff);
                diag::Report(diag::Level::Warning, "dlaa-taa",
                             "[dlaa] mode=dlaa replaces the game's TAA, but the game ran %.0f s on the track without "
                             "it. Turn TAA on (and MSAA off) in the game's graphics options to use DLAA.",
                             kNoTaaMs / 1000);
            }
        }
        // Texture mip bias (DLSS Programming Guide 3.5): log2(render / output) - 1, per view with DLSS SR.
        const bool quad = c.quadMode == QuadMode::Quad;
        float focus = 1, outer = 1;
        if (g_sr) {
            focus = g_scaleNow[0] >= 0 ? g_scaleNow[0] : quad ? c.dlaaFocusRenderScale : c.dlaaRenderScale;
            outer = !quad ? focus : g_scaleNow[1] >= 0 ? g_scaleNow[1] : c.dlaaOuterRenderScale;
        }
        samplers::SetViewBias(Wanted(), c.dlaaMipBias, std::log2(outer) - 1 + c.dlaaMipBiasOffset,
                              std::log2(focus) - 1 + c.dlaaMipBiasOffset);
    });
    nr::OnFrameStart();
}

bool SrWanted() { return g_sr && Wanted(); }

bool EvaluatesNow() {
    const uint64_t last = g_lastOkFrame.load();
    return Wanted() && last && g_frame.load() <= last + 2;
}

void TurnSrOn(float focus, float outer) {
    g_sr = true;
    OnSrScalesChanged(focus, outer);
}

void OnSrScalesChanged(float focus, float outer) {
    Protect("render scales", [&] {
        ResetAllLocked();  // a feature of an earlier size that comes back has an old history
        g_scaleNow[0] = focus;
        g_scaleNow[1] = outer;
        if (g_ran) SetRunningState(g_ranQuad);
    });
}

int GetPresetSwitch(int which) { return g_presetSwitch[which].load(); }

void SetPresetSwitch(int which, int preset) { g_presetSwitch[which] = preset; }

int GetGameTaaSwitch() {
    const int req = g_gameTaaReq.load();
    return req >= 0 ? req : (g_active.load() ? 0 : 1);
}

void SetGameTaaSwitch(int on) { g_gameTaaReq = on ? 1 : 0; }

int GetUpscalerSwitch() {
    const int req = g_upscalerReq.load();
    if (req >= 0) return req;
    return BackendRuns() ? (g_fsr ? 1 : 0) : Cfg().dlaaUpscaler;
}

void SetUpscalerSwitch(int fsrOn) { g_upscalerReq = fsrOn ? 1 : 0; }

bool UpscalerChoice() {
    if (g_startFailed) return g_haveFsr;  // DLSS did not start: FSR may
    return g_haveFsr && g_haveDlss && (!g_vendor || g_vendor == fsr::kVendorNvidia) && !NgxRefused();
}

int GetJitterSwitch() { return g_jitterSwitch.load(); }

void SetJitterSwitch(int mode) {
    if (mode == g_jitterSwitch.load()) return;
    g_jitterSwitch = std::clamp(mode, -1, jitter::kModeCount - 1);
    Log("DLAA: sequence switch: jitter %d%s", mode, mode < 0 ? " (the ini's)" : "");
}

bool DlssNow() { return g_installed && Wanted(); }

uint64_t Evaluations() { return g_evals.load(std::memory_order_relaxed); }

uint64_t Fallbacks() { return g_fallbacks.load(std::memory_order_relaxed); }

void LogStats(bool totals) {
    if (!g_installed) return;
#ifdef QVFR_HAVE_DLSS
    if (g_sr) {
        const uint64_t se = g_srEvals.load();
        Log("DLAA%s: DLSS SR: %llu evaluations at the render size, %llu textures carried in %llu resolves; DLSS "
            "features %zu",
            totals ? " (session total)" : "", (unsigned long long)(totals ? se : se - g_lastSrEvals),
            (unsigned long long)(totals ? g_carried : g_carried - g_lastCarried),
            (unsigned long long)(totals ? g_carryFrames : g_carryFrames - g_lastCarryFrames),
            g_featCount.load());
        g_lastSrEvals = se;
        g_lastCarried = g_carried;
        g_lastCarryFrames = g_carryFrames;
    }
#endif
    const uint64_t e = g_evals.load(), f = g_fallbacks.load(), l = g_locksSkipped.load(), r = g_resolves.load();
    const uint64_t sc = g_setCalls, sn = g_setNonzero;
    Log("DLAA%s: %llu DLSS evaluations, %llu TAA draws left to the game, %llu locks passes skipped, %llu resolves "
        "recorded, %llu SetJitter calls (%llu non-zero, last (%.4f, %.4f)); %s, %s",
        totals ? " (session total)" : "", (unsigned long long)(totals ? e : e - g_lastEvals),
        (unsigned long long)(totals ? f : f - g_lastFallbacks), (unsigned long long)(totals ? l : l - g_lastLocks),
        (unsigned long long)(totals ? r : r - g_lastResolves), (unsigned long long)(totals ? sc : sc - g_lastSetCalls),
        (unsigned long long)(totals ? sn : sn - g_lastSetNonzero), g_jit[0], g_jit[1],
        g_active.load() ? "hotkey: DLAA" : "hotkey: game TAA", Describe().c_str());
    g_lastEvals = e;
    g_lastFallbacks = f;
    g_lastLocks = l;
    g_lastResolves = r;
    g_lastSetCalls = sc;
    g_lastSetNonzero = sn;
    if (g_getJitterHooked) {
        const uint64_t jr = g_jitterReplaced.load();
        Log("DLAA%s: jitter now %s; %llu GetJitter offsets replaced", totals ? " (session total)" : "",
            JitterText(g_jitterNow.load()).c_str(), (unsigned long long)(totals ? jr : jr - g_lastJitterReplaced));
        g_lastJitterReplaced = jr;
    }
#ifdef QVFR_HAVE_DLSS
    if (g_maskEvals || g_cockpitEvals || g_dispEvals)
        Log("DLAA: evaluations with the bias mask %llu, with the cockpit from the game's TAA %llu, with the displays "
            "pass %llu (session; the pass now %s)",
            (unsigned long long)g_maskEvals, (unsigned long long)g_cockpitEvals, (unsigned long long)g_dispEvals,
            !DisplaysNow() ? "off" : Cfg().dlaaOuterDisplayPass ? "on" : "on, outer's displays with DLSS");
    if (g_fsrReady) {
        std::string ms;
        {
            std::lock_guard lock(g_sm);
            for (int v = 0; v < kViews; ++v) {
                if (!g_fsrMsCount[v]) continue;
                char buf[64];
                snprintf(buf, sizeof(buf), "%s%s %.2f ms", ms.empty() ? "" : ", ", kViewName[v],
                         g_fsrMsSum[v] / g_fsrMsCount[v]);
                ms += buf;
                g_fsrMsSum[v] = 0;
                g_fsrMsCount[v] = 0;
            }
        }
        Log("DLAA: FSR %s: %llu evaluations in the session; GPU time per evaluation on FSR's queue: %s; %u views "
            "waiting for release",
            fsr::ProviderInUse().c_str(), (unsigned long long)g_fsrEvals, ms.empty() ? "not measured" : ms.c_str(),
            fsr::PendingReleases());
    }
#endif
    nr::LogStats(totals);
    if (Cfg().quadMode != QuadMode::Quad) return;
    mvrmotion::LogStats(totals);
    std::string views;
    for (int v = 1; v < kViews; ++v) {
        const uint64_t n = g_viewEvals[v].load();
        char buf[64];
        snprintf(buf, sizeof(buf), "%s%s %llu", v > 1 ? ", " : "", kViewName[v],
                 (unsigned long long)(totals ? n : n - g_lastViewEvals[v]));
        views += buf;
        g_lastViewEvals[v] = n;
    }
    Log("DLAA%s: DLSS evaluations per view: %s; outside the eye groups %llu in the session",
        totals ? " (session total)" : "", views.c_str(), (unsigned long long)g_viewEvals[0].load());
}

void TraceJitter(int calls) { g_traceLeft.store(calls); }

bool FrameJitter(float out[2]) {
    bool ok = false;
    if ((!g_installed && !g_capture) || !o_setJitter) return ok;
    Protect("FrameJitter", [&] { ok = FrameJitterRead(out); });
    return ok;
}

uint64_t Frame() { return g_frame.load(); }

void SetShotFrame(bool shot) {
#ifdef QVFR_HAVE_DLSS
    if (shot && !g_shot.load()) g_shotViews = 0;
    g_shot = shot;
#else
    (void)shot;
#endif
}


void BeginGroup(int group) {
    g_group.store(group >= 0 && group < 4 ? group : -1, std::memory_order_relaxed);
    fgsource::SetGroup(g_group.load(std::memory_order_relaxed));
}

void EndGroup() {
    g_group.store(-1, std::memory_order_relaxed);
    fgsource::SetGroup(-1);
}

std::string Describe() {
    std::lock_guard lock(g_sm);
    return "DLAA: " + g_state;
}

void Shutdown() {
    if (!g_installed) return;
    g_on = false;
#ifdef QVFR_HAVE_DLSS
    ProtectShutdown("pending textures", [&] { ReleasePending(); });
    ProtectShutdown("NR", [&] { nr::Shutdown(); });  // the bridge's D3D12 work on the device ends first
    ProtectShutdown("DLSS", [&] { DropNgxLocked(); });
    farplane::Request(farplane::kFsr, false);
    g_ngxLogLines = 0;
    g_ngxPresetLines = 0;
#endif
    hooks::DisableAll();
}

}  // namespace qvfr::dlaa
